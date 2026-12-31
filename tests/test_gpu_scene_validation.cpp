// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Headless GPU Scene validation: view-space parity and struct ABI.
#include <Engine/Renderer/gpu_scene_raster.h>
#include <Engine/Renderer/gpu_scene_render_view_bridge.h>
#include <Engine/Renderer/gpu_scene_validation.h>
#include <Engine/Renderer/gpu_visibility_frame.h>
#include <Engine/Rendergraph/spotshadow.h>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <type_traits>
// House test convention (AGENTS.md): the CHECK macro ALWAYS evaluates its
// condition, in every build flavor. This file originally used CHECK(),
// whose NDEBUG no-op makes Release runs vacuous - and any side effect
// inside an assert (see test_gpu_scene_candidates.cpp:
// assert(leaves.Flush(db))) was silently skipped, crashing the run.
#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            ++g_failures;                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                          \
    } while (0)
namespace {
int g_checks = 0;
int g_failures = 0;
} // namespace

using namespace tour::gpu_scene;

namespace {
void CheckGpuSceneCloseupDither() {
    const glm::dvec3 camera(1.0e12, -1.0e12, 1.0e12);
    // The legacy float32 subtraction collapses all of these to zero
    // around this origin. GPU Scene's relative varying must not.
    CHECK(GpuSceneCloseupDitherCoverage(camera, camera) == 0.0f);
    CHECK(GpuSceneCloseupDitherCoverage(camera + glm::dvec3(0.5, 0.0, 0.0), camera) == 0.0f);
    CHECK(std::abs(GpuSceneCloseupDitherCoverage(camera + glm::dvec3(1.75, 0.0, 0.0), camera) -
                   0.5f) < 1e-6f);
    CHECK(GpuSceneCloseupDitherCoverage(camera + glm::dvec3(3.0, 0.0, 0.0), camera) == 1.0f);
    CHECK(GpuSceneCloseupDitherCoverage(camera + glm::dvec3(100.0, 0.0, 0.0), camera) == 1.0f);
    CHECK(std::abs(GpuSceneCloseupDitherCoverage(camera + glm::dvec3(0.0, -1.75, 0.0), camera) -
                   0.5f) < 1e-6f);
}

void CheckDoubleView() {
    const glm::dvec3 eye(1.0e12, -1.0e12, 0.0);
    // This double world->clip puts the eye at clip origin, including
    // sub-metre offsets that cannot survive a float32 world VP.
    glm::dmat4 vp(1.0);
    vp[3] = glm::dvec4(-eye, 1.0);
    const RelativeFrustum frustum = DoubleRelativeFrustum(vp, eye);
    CHECK(frustum.Valid());
    InstanceCullGpuView packed{};
    CHECK(PackInstanceCullView(frustum, packed));
    CHECK(sizeof(packed) == 128);
    const glm::dvec3 rejoined = tour::JoinDoubleFloat(packed.origin);
    CHECK(glm::length(rejoined - eye) < 0.01);
    for (int i = 0; i < 6; ++i)
        CHECK(std::isfinite(double(packed.inwardPlanes[i].w)));

    RenderDatabase db{};
    const auto mesh = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    CHECK(mesh);
    Instance nearInstance{};
    nearInstance.worldPosition = tour::SplitDoubleFloat(eye + glm::dvec3(0.25, 0.0, 0.5));
    nearInstance.localSphere = glm::vec4(0, 0, 0, 0.01f);
    nearInstance.refs = glm::uvec4(mesh.slot, mesh.generation, 0u, 0u);
    const auto id = db.instances.Insert(nearInstance);
    CHECK(id);
    CHECK(ReferenceInstanceVisible(db, id, frustum));
    // Exercise the runtime path. Changing a rounded absolute translation
    // must not move clip space, lose the projection jitter or change culling.
    glm::mat4 view(1), proj(1);
    view[3] = glm::vec4(-eye, 1);
    proj[2][0] = 0.001f;
    const auto relative = tour::CameraRelativeViewProjection(proj, view);
    CHECK(relative == proj);
    const auto live = CameraRelativeFrustum(relative, eye, {2880, 1620}, 1.f);
    CHECK(live.Valid() && PackInstanceCullView(live, packed));
    CHECK(ReferenceInstanceVisible(db, id, live));
    packed.origin.high.w = 781.f; // raster wind clock must never enter position math
    WorkSelectPush lod{};
    lod.SetLodEye(packed.origin, 2.5f);
    CHECK(lod.lodEyeBudget == glm::vec4(eye, 2.5f));
    CHECK(glm::vec3(lod.lodEyeLowXY, lod.lodEyeLowZ) == glm::vec3(packed.origin.low));
    const auto local = tour::DoubleFloatRelative(nearInstance.worldPosition, packed.origin);
    CHECK(glm::length(local - glm::vec3(.25f, 0, .5f)) < .001f);
    CHECK(std::abs((relative * glm::vec4(local, 1)).x - .2505f) < .0001f);
    nearInstance.worldPosition = tour::SplitDoubleFloat(eye + glm::dvec3(10.0, 0.0, 0.5));
    CHECK(db.instances.Update(id, nearInstance));
    CHECK(!ReferenceInstanceVisible(db, id, frustum));
    CHECK(!ReferenceInstanceVisible(db, id, live));

    // The disabled (infinite-far) plane is intentionally valid and can
    // never reject an instance. A zero normal/zero offset is malformed.
    auto disabled = frustum;
    disabled.planes[5] = glm::dvec4(0, 0, 0, 1e30);
    CHECK(disabled.Valid());
    disabled.planes[0] = glm::dvec4(0);
    CHECK(!disabled.Valid());
    CHECK(!PackInstanceCullView(disabled, packed));
}

void CheckInstancePlaneReach() {
    // Right plane x <= 1. A unit sphere at x=2.25 is outside, but the
    // old Frobenius bound (sqrt(3)) incorrectly kept this candidate.
    const auto view = DoubleRelativeFrustum(glm::dmat4(1.0), glm::dvec3(0.0));
    CHECK(view.Valid());
    RenderDatabase db;
    const auto mesh = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    Instance instance{};
    instance.refs = glm::uvec4(mesh.slot, mesh.generation, 0u, 0u);
    instance.localSphere = glm::vec4(0, 0, 0, 1);
    instance.worldPosition = tour::SplitDoubleFloat(glm::dvec3(2.25, 0, 0.5));
    const auto id = db.instances.Insert(instance);
    const auto member = db.leafMembers.Insert({glm::uvec4(id.slot, id.generation, 0u, 0u)});
    CHECK(ReferenceCandidate(db, member.slot, view).value.z == 0);

    // Shear x' = x + y increases x reach to sqrt(2). Reflection and
    // scaling along y leave only 0.5 of x reach in the last case.
    instance.basisY.x = 1.0f;
    CHECK(db.instances.Update(id, instance));
    CHECK(ReferenceCandidate(db, member.slot, view).value.z == 1);
    instance.worldPosition = tour::SplitDoubleFloat(glm::dvec3(2.5, 0, 0.5));
    CHECK(db.instances.Update(id, instance));
    CHECK(ReferenceCandidate(db, member.slot, view).value.z == 0);
    instance.basisX.x = -0.5f;
    instance.basisY = glm::vec4(0, 3, 0, 0);
    instance.worldPosition = tour::SplitDoubleFloat(glm::dvec3(1.6, 0, 0.5));
    CHECK(db.instances.Update(id, instance));
    CHECK(ReferenceCandidate(db, member.slot, view).value.z == 0);
}

void CheckMalformedDoubleFrusta() {
    const glm::dvec3 origin(1.0e12, -1.0e12, 0.0);

    // A zero/degenerate VP must never become six disabled planes.
    // Before this regression fix it produced an apparently valid
    // all-pass frustum and allowed unsafe GPU-cull dispatch.
    const auto zero = DoubleRelativeFrustum(glm::dmat4(0.0), origin);
    CHECK(!zero.Valid());
    InstanceCullGpuView packed{};
    CHECK(!PackInstanceCullView(zero, packed));

    // Side-plane degeneracy cannot represent an infinite far plane.
    glm::dmat4 noHorizontal(1.0);
    noHorizontal[0] = glm::dvec4(0.0);
    CHECK(!DoubleRelativeFrustum(noHorizontal, origin).Valid());

    // Non-finite VP components are invalid even in depth planes.
    glm::dmat4 nanVP(1.0);
    nanVP[0][0] = std::numeric_limits<double>::quiet_NaN();
    CHECK(!DoubleRelativeFrustum(nanVP, origin).Valid());

    // A standard infinite-far reversed-Z projection has a disabled
    // positive depth half-space. Retain that legitimate case.
    glm::dmat4 infiniteReverseZ(1.0);
    infiniteReverseZ[2][2] = 0.0;
    infiniteReverseZ[3][2] = 1.0;
    infiniteReverseZ[2][3] = -1.0;
    infiniteReverseZ[3][3] = 0.0;
    const auto infinite = DoubleRelativeFrustum(infiniteReverseZ, glm::dvec3(0.0));
    CHECK(infinite.Valid());
    CHECK(PackInstanceCullView(infinite, packed));
}

void CheckIndirectAndAuthoritativeView() {
    CHECK(sizeof(SceneIndirectDispatch) == 12);
    CHECK(sizeof(SceneIndirectArgsPush) == 24);
    CHECK(sizeof(SceneIndirectVerifyPush) == 32);

    const auto zero = ReferenceIndirectDispatch(0u, 524288u);
    CHECK(zero.x == 0u && zero.y == 1u && zero.z == 1u);
    CHECK(ReferenceIndirectDispatch(1u, 524288u).x == 1u);
    CHECK(ReferenceIndirectDispatch(64u, 524288u).x == 1u);
    CHECK(ReferenceIndirectDispatch(65u, 524288u).x == 2u);
    CHECK(ReferenceIndirectDispatch(524288u, 524288u).x == 8192u);
    CHECK(ReferenceIndirectDispatch(524289u, 524288u).x == 0u);

    // Projection and rotation are relative, not a huge absolute-world VP.
    // The origin remains full double throughout plane construction.
    const glm::dvec3 origin(1.0e12, -1.0e12, 1.0e12);
    glm::dmat4 projection(1.0);
    const auto frustum = AuthoritativeRelativeFrustum(projection, glm::dmat4(1.0), origin);
    CHECK(frustum.Valid());
    InstanceCullGpuView packed{};
    CHECK(PackInstanceCullView(frustum, packed));
    CHECK(glm::length(tour::JoinDoubleFloat(packed.origin) - origin) < 0.01);
    CHECK(std::abs(frustum.planes[0].w - 1.0) < 1e-12);

    RenderDatabase db{};
    const auto mesh = db.meshes.Insert(Mesh{0u, 1u, 1u, MeshFlagCompleteBounds});
    CHECK(mesh);
    Instance instance{};
    instance.refs = glm::uvec4(mesh.slot, mesh.generation, 0u, 0u);
    instance.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(0.25, 0.0, 0.5));
    instance.localSphere = glm::vec4(0, 0, 0, 0.01f);
    auto handle = db.instances.Insert(instance);
    CHECK(ReferenceInstanceVisible(db, handle, frustum));
    instance.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(10.0, 0.0, 0.5));
    CHECK(db.instances.Update(handle, instance));
    CHECK(!ReferenceInstanceVisible(db, handle, frustum));
}

void CheckStableCompaction() {
    CHECK(sizeof(CompactCountPush) == 24);
    CHECK(sizeof(CompactPrefixPush) == 24);
    CHECK(sizeof(CompactScatterPush) == 32);

    // The same predicate is used in the count and scatter shaders.
    // Invalid tombstones and invisible rows must not reach draw expansion.
    std::vector<InstanceCullVerdict> input(130);
    for (uint32_t i = 0; i < input.size(); ++i) {
        input[i].value = glm::uvec4(i, 1u, i % 3u == 0u ? 1u : 0u, 0u);
    }
    input[0].value.x = InvalidIndex;
    input[3].value.y = 0u;
    input[64].value.z = 1u;  // first index of the next workgroup
    input[129].value.z = 1u; // partial last workgroup
    const auto output = CompactVisibleVerdicts(input);
    CHECK(output.size() == 43u);
    CHECK(output.front().value.x == 6u);
    CHECK(output.back().value.x == 129u);
    for (size_t i = 1; i < output.size(); ++i)
        CHECK(output[i - 1].value.x < output[i].value.x);

    std::vector<InstanceCullVerdict> empty(64);
    CHECK(CompactVisibleVerdicts(empty).empty());
    empty[17].value = glm::uvec4(10u, 7u, 1u, 1u);
    auto single = CompactVisibleVerdicts(empty);
    CHECK(single.size() == 1u);
    CHECK(glm::all(glm::equal(single[0].value, empty[17].value)));

    // Counts add up across whole and partial 64-wide workgroups.
    size_t totals = 0;
    for (size_t first = 0; first < input.size(); first += 64u) {
        const size_t last = std::min(first + 64u, input.size());
        totals += CompactVisibleVerdicts(
                      std::span<const InstanceCullVerdict>(input.data() + first, last - first))
                      .size();
    }
    CHECK(totals == output.size());
}

void CheckSubmeshWorkExpansion() {
    CHECK(sizeof(SceneSubmeshWork) == 32);
    CHECK(sizeof(WorkSelectPush) == 160);
    CHECK(offsetof(WorkSelectPush, demand) == 64);
    CHECK(offsetof(WorkSelectPush, limits) == 80);
    CHECK(offsetof(WorkSelectPush, lodEyeBudget) == 112);
    CHECK(offsetof(WorkSelectPush, stats) == 144);
    CHECK(sizeof(WorkPrefixPush) == 24);
    CHECK(sizeof(WorkScatterPush) == 64);

    RenderDatabase db{};
    // LOD0 has two registered submeshes; LOD1 is a fallback.
    std::array<Submesh, 3> submeshes{Submesh{11u, 101u, 201u, 301u},
                                     Submesh{12u, 102u, 202u, 302u},
                                     Submesh{21u, 121u, 221u, 321u}};
    const auto subs = db.submeshes.InsertContiguous(submeshes);
    CHECK(subs.size() == 3);
    std::array<Lod, 2> levels{Lod{subs[0].slot, 2u, 0.0f, LodFlagResident | LodFlagFilterable},
                              Lod{subs[2].slot, 1u, 1.0f, LodFlagResident | LodFlagFilterable}};
    const auto lods = db.lods.InsertContiguous(levels);
    CHECK(lods.size() == 2);
    const auto mesh = db.meshes.Insert(Mesh{lods[0].slot, 2u, 3u, MeshFlagCompleteBounds});
    CHECK(mesh);
    Instance instance{};
    instance.refs = glm::uvec4(mesh.slot, mesh.generation, 0u, 0u);
    const auto id = db.instances.Insert(instance);
    CHECK(id);
    const auto v = [&](uint32_t visible) {
        InstanceCullVerdict verdict{};
        verdict.value = glm::uvec4(id.slot, id.generation, visible, 0u);
        return verdict;
    };
    std::vector<InstanceCullVerdict> visible{v(1u)};
    auto work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 2u);
    CHECK(work[0].identity.x == id.slot && work[0].identity.z == 11u);
    CHECK(work[1].identity.z == 12u);
    CHECK(work[0].detail.x == 0u);
    CHECK(work[1].detail.y == subs[1].slot);
    CHECK(work[1].detail.w == 302u);
    CHECK(work[0].detail.z == 0u); // back-cull raster class
    instance.refs.w |= InstanceFlagDoubleSided;
    CHECK(db.instances.Update(id, instance));
    work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 2u && work[0].detail.z == 1u &&
          work[1].detail.z == 1u); // two-sided material class
    // The mask bit is independent of the cull-mode bit and belongs to the
    // INSTANCE, never the shared mesh or geometry registration.
    instance.refs.w |= InstanceFlagMasked;
    CHECK(db.instances.Update(id, instance));
    work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 2u && work[0].detail.z == 3u && work[1].detail.z == 3u);
    instance.refs.w |= InstanceFlagProjectLit;
    CHECK(db.instances.Update(id, instance));
    work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 2u && work[0].detail.z == 7u && work[1].detail.z == 7u);
    instance.refs.w &= ~(InstanceFlagDoubleSided | InstanceFlagProjectLit);
    CHECK(db.instances.Update(id, instance));
    work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 2u && work[0].detail.z == 2u && work[1].detail.z == 2u);
    instance.refs.w &= ~InstanceFlagMasked;
    CHECK(db.instances.Update(id, instance));

    // Unregistered submeshes are excluded without a hole in the output.
    CHECK(db.submeshes.Update(subs[0], Submesh{}));
    work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 1u);
    CHECK(work[0].identity.z == 12u);

    // When LOD0 is evicted, LOD1 is the first eligible resident LOD.
    CHECK(db.meshes.Update(mesh, Mesh{lods[0].slot, 2u, 2u, MeshFlagCompleteBounds}));
    work = ReferenceExpandWork(db, visible);
    CHECK(work.size() == 1u);
    CHECK(work[0].identity.z == 21u);
    CHECK(work[0].detail.x == 1u);

    // A stale generation and a visibility rejection produce no work.
    auto stale = visible;
    stale[0].value.y = id.generation + 1u;
    CHECK(ReferenceExpandWork(db, stale).empty());
    visible[0].value.z = 0u;
    CHECK(ReferenceExpandWork(db, visible).empty());

    visible[0].value.z = 1u;
    CHECK(db.meshes.Erase(mesh));
    CHECK(ReferenceExpandWork(db, visible).empty());
}

void CheckRasterPsoBins() {
    static_assert(kRasterPipelineClassCount == 8u);
    static_assert(kRasterPipelineDoubleSided == 1u);
    static_assert(kRasterPipelineMasked == 2u);
    static_assert(kRasterPipelineMaskedDoubleSided == 3u);
    static_assert(kRasterPipelineProjectLit == 4u);
    const IndexedGeometry geometry{36u, 72u, -5, 0u};
    const uint32_t slots[] = {7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u};
    // Each work slot produces exactly one valid command across eight bins
    // (four coverage/culling classes x two material shader families).
    // The command's firstInstance is ALWAYS the original work slot and
    // cannot be interpreted as its command-buffer offset after binning.
    for (uint32_t cls = 0; cls < kRasterPipelineClassCount; ++cls) {
        uint32_t admitted = 0;
        for (uint32_t bin = 0; bin < kRasterPipelineClassCount; ++bin) {
            const auto cmd = MakeRasterBinnedCommand(geometry, slots[cls], cls, bin);
            if (bin == cls) {
                CHECK(cmd.indexCount == 36u && cmd.instanceCount == 1u && cmd.firstIndex == 72u &&
                      cmd.vertexOffset == -5 && cmd.firstInstance == slots[cls]);
                ++admitted;
            } else {
                CHECK(cmd.indexCount == 0u && cmd.instanceCount == 0u);
            }
        }
        CHECK(admitted == 1u);
    }
    constexpr uint32_t shadowBins[] = {0, 0, 1, 2, 0, 0, 1, 2};
    static_assert(kShadowPipelineClassCount == 3u);
    for (uint32_t cls = 0; cls < kRasterPipelineClassCount; ++cls) {
        for (uint32_t bin = 0; bin < kShadowPipelineClassCount; ++bin) {
            const auto cmd = MakeRasterBinnedCommand(geometry, slots[cls], cls, bin, true);
            if (bin == shadowBins[cls]) {
                CHECK(cmd.instanceCount == 1u && cmd.firstInstance == slots[cls]);
                CHECK(cmd.indexCount == 36u && cmd.firstIndex == 72u && cmd.vertexOffset == -5);
            } else {
                CHECK(cmd.instanceCount == 0u && cmd.indexCount == 0u);
            }
        }
    }
    CHECK(MakeRasterBinnedCommand(geometry, 15u, 8u, 0u, true).instanceCount == 0u);
    // An out-of-range raster class (>= 8) yields an empty command.
    CHECK(MakeRasterBinnedCommand(geometry, 15u, 8u, 0u).instanceCount == 0u);
    CHECK(MakeRasterBinnedCommand(IndexedGeometry{}, 12u, 2u, 2u).instanceCount == 0u);
}

void CheckProjectedErrorWorkSelection() {
    RenderDatabase db{};
    const std::array<Submesh, 3> subs{
        {Submesh{10u, 0u, 0u, 0u}, Submesh{11u, 0u, 0u, 0u}, Submesh{12u, 0u, 0u, 0u}}};
    const auto subIds = db.submeshes.InsertContiguous(subs);
    CHECK(subIds.size() == 3);
    const std::array<Lod, 3> lods{
        {Lod{subIds[0].slot, 1u, 0.0f, LodFlagResident | LodFlagFilterable},
         Lod{subIds[1].slot, 1u, 1.0f, LodFlagResident | LodFlagFilterable},
         Lod{subIds[2].slot, 1u, 10.0f, LodFlagResident | LodFlagFilterable}}};
    const auto lodIds = db.lods.InsertContiguous(lods);
    CHECK(lodIds.size() == 3);
    auto mesh = db.meshes.Insert(Mesh{lodIds[0].slot, 3u, 7u, MeshFlagCompleteBounds});
    Instance instance{};
    instance.worldPosition = tour::SplitDoubleFloat(glm::dvec3(0, 0, 100));
    instance.localSphere = glm::vec4(0, 0, 0, 1);
    instance.refs = glm::uvec4(mesh.slot, mesh.generation, 0u, 0u);
    auto id = db.instances.Insert(instance);
    InstanceCullVerdict verdict{};
    verdict.value = glm::uvec4(id.slot, id.generation, 1u, 0u);
    std::array<InstanceCullVerdict, 1> visible{verdict};
    GpuLodView view{};
    view.enabled = true;
    view.fovY = 1.57079632679f;
    view.viewportHeight = 1000.0f;
    view.pixelBudget = 1.0f;
    auto work = ReferenceExpandWork(db, visible, view);
    CHECK(work.size() == 1 && work[0].detail.x == 0u);
    view.pixelBudget = 10.0f;
    work = ReferenceExpandWork(db, visible, view);
    CHECK(work.size() == 1 && work[0].detail.x == 1u);
    view.pixelBudget = 100.0f;
    work = ReferenceExpandWork(db, visible, view);
    CHECK(work.size() == 1 && work[0].detail.x == 2u);
    CHECK(std::abs(GpuLodPixelScale(instance, view) - 500.0f / 99.0f) < 0.001f);
    Lod shadow = lods[2];
    shadow.flags |= LodFlagShadowOnly;
    CHECK(db.lods.Update(lodIds[2], shadow));
    work = ReferenceExpandWork(db, visible, view);
    CHECK(work.size() == 1 && work[0].detail.x == 1u);
    CHECK(db.lods.Update(lodIds[2], lods[2]));
    view.minDetailPixels = 11.0f;
    CHECK(ReferenceExpandWork(db, visible, view).empty());
    instance.refs.w |= InstanceFlagSkinned;
    CHECK(db.instances.Update(id, instance));
    CHECK(ReferenceExpandWork(db, visible, view).size() == 1u);
    instance.refs.w &= ~InstanceFlagSkinned;
    CHECK(db.instances.Update(id, instance));
    view.minDetailPixels = 0.0f;
    // Sparse residency: an absent middle level must not be drawn.
    CHECK(db.meshes.Update(mesh, Mesh{lodIds[0].slot, 3u, 5u, MeshFlagCompleteBounds}));
    view.pixelBudget = 10.0f;
    work = ReferenceExpandWork(db, visible, view);
    CHECK(work.size() == 1 && work[0].detail.x == 0u);
    view.pixelBudget = 100.0f;
    work = ReferenceExpandWork(db, visible, view);
    CHECK(work.size() == 1 && work[0].detail.x == 2u);
    // Per-instance scale moves the same asset's projected error threshold.
    instance.basisX.x = 2.0f;
    instance.basisY.y = 2.0f;
    instance.basisZ.z = 2.0f;
    CHECK(db.instances.Update(id, instance));
    view.pixelBudget = 10.0f;
    CHECK(ReferenceExpandWork(db, visible, view)[0].detail.x == 0u);
    // Disabling geometry LOD always returns the finest valid level.
    view.enabled = false;
    view.pixelBudget = 1000.0f;
    CHECK(ReferenceExpandWork(db, visible, view)[0].detail.x == 0u);
}

void CheckLegacyRebasing() {
    smvk::RenderView view{};
    // Absolute plane: world x <= 103, but origin is world x=100.
    view.m_viewPlanes[0] = glm::vec4(-1, 0, 0, 103);
    view.m_viewPlanes[1] = glm::vec4(1, 0, 0, -97);
    view.m_viewPlanes[2] = glm::vec4(0, 1, 0, 4);
    view.m_viewPlanes[3] = glm::vec4(0, -1, 0, 4);
    view.m_viewPlanes[4] = glm::vec4(0, 0, 1, 4);
    view.m_viewPlanes[5] = glm::vec4(0, 0, -1, 4);
    const auto frustum = LegacyRelativeFrustum(view, glm::dvec3(100, 0, 0));
    CHECK(frustum.Valid());
    CHECK(std::abs(frustum.planes[0].w - 3.0) < 1e-8);
    CHECK(std::abs(frustum.planes[1].w - 3.0) < 1e-8);
    InstanceCullGpuView gpu{};
    CHECK(PackInstanceCullView(frustum, gpu));
    CHECK(gpu.inwardPlanes[0].w == 3.0f);
    CHECK(gpu.inwardPlanes[1].w == 3.0f);

    RenderDatabase db{};
    auto m = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    Instance a{};
    a.worldPosition = tour::SplitDoubleFloat(glm::dvec3(101, 0, 0));
    a.localSphere = glm::vec4(0, 0, 0, 0.25f);
    a.refs = glm::uvec4(m.slot, m.generation, 0u, 0u);
    auto id = db.instances.Insert(a);
    auto member = db.leafMembers.Insert(LeafMember{glm::uvec4(id.slot, id.generation, 0u, 0u)});
    CHECK(ReferenceInstanceVisible(db, id, frustum));
    auto verdict = ReferenceCandidate(db, member.slot, frustum);
    CHECK(verdict.value.x == id.slot && verdict.value.z == 1 && verdict.value.w == 0);
    a.worldPosition = tour::SplitDoubleFloat(glm::dvec3(1000, 0, 0));
    CHECK(db.instances.Update(id, a));
    verdict = ReferenceCandidate(db, member.slot, frustum);
    CHECK(verdict.value.z == 0 && verdict.value.w == 0);

    // Invalid mesh bounds fail open and are marked bypass.
    CHECK(db.meshes.Update(m, Mesh{}));
    verdict = ReferenceCandidate(db, member.slot, frustum);
    CHECK(verdict.value.z == 1 && verdict.value.w == 1);
    CHECK(db.instances.Erase(id));
    verdict = ReferenceCandidate(db, member.slot, frustum);
    CHECK(verdict.value.x == InvalidIndex && verdict.value.z == 0);
}
void CheckOrthographicShadowTexelScale() {
    CHECK(ShadowLodBudget(4, 1, 3, 4) == 4);
    CHECK(ShadowLodBudget(4, 4, 0, 4) == 4);
    CHECK(ShadowLodBudget(4, 4, 1, 4) > 4 && ShadowLodBudget(4, 4, 1, 4) < 8);
    CHECK(ShadowLodBudget(4, 4, 3, 4) == 16);
    CHECK(ShadowLodBudget(4, 4, 0, 1) == 4);
    CHECK(ShadowLodBudget(4, NAN, 2, 4) == 4);
    glm::mat4 vp(1.0f);
    vp[0][0] = 0.02f;  // 100 world units across
    vp[1][1] = -0.01f; // 200 world units vertically, flipped Y
    const float scale = OrthographicTexelsPerWorldUnit(vp, 2048u, 2048u);
    CHECK(std::abs(scale - 20.48f) < 0.001f);
    CHECK(ShadowMinCasterRadius(vp, 2048u, 2048u, 0.0f) == 0.0f);
    CHECK(ShadowMinCasterRadius(vp, 0u, 2048u, 4.0f) == 0.0f);
    CHECK(std::abs(ShadowMinCasterRadius(vp, 2048u, 2048u, 4.0f) - 2.0f / scale) < 1e-6f);
    CHECK(std::abs(ShadowMinCasterRadius(vp, 1024u, 1024u, 4.0f) - 4.0f / scale) < 1e-6f);
    CHECK(std::abs(OrthographicTexelsPerWorldUnit(vp, 1024u, 2048u) - 10.24f) < 0.001f);
    CHECK(OrthographicTexelsPerWorldUnit(vp, 0u, 2048u) == 0.0f);
    vp[1][0] = 0.01f; // shear: conservative bound must exceed row norm
    CHECK(OrthographicTexelsPerWorldUnit(vp, 2048u, 2048u) > scale);
    CHECK(ShadowMinCasterRadius(vp, 2048u, 2048u, 4.0f) < 2.0f / scale);
    vp[2][3] = 1.0f; // perspective is deliberately unsupported
    CHECK(ShadowMinCasterRadius(vp, 2048u, 2048u, 4.0f) == 0.0f);
    CHECK(OrthographicTexelsPerWorldUnit(vp, 2048u, 2048u) == 0.0f);
    vp[2][3] = 0.0f;
    vp[0][0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(OrthographicTexelsPerWorldUnit(vp, 2048u, 2048u) == 0.0f);
}

void CheckGpuSceneRenderViews() {
    smvk::RenderViewSet source;
    const glm::mat4 vp(1.0f);
    CHECK(source.AllocateMainView(vp, glm::vec2(1920, 1080)) == 0u);
    // The same per-frame view ABI supports a light VP independent of Main.
    CHECK(source.AllocateView(vp, glm::vec2(2048, 2048), smvk::RenderViewFlagBit_ShadowCascade) ==
          1u);
    CHECK(source.AllocateView(vp, glm::vec2(1024, 1024), smvk::RenderViewFlagBit_SpotShadow) == 2u);
    CHECK(source.AllocateView(vp, glm::vec2(512, 512), smvk::RenderViewFlagBit_PointShadow) == 3u);
    GpuSceneRenderViewSet bridge;
    CHECK(bridge.Build(source, glm::dvec3(2.0, 0.0, 0.0)));
    CHECK(bridge.count == 4u);
    CHECK(bridge.views[0].flags == smvk::RenderViewFlagBit_MainView);
    CHECK(bridge.views[1].flags == smvk::RenderViewFlagBit_ShadowCascade);
    CHECK(bridge.views[2].flags == smvk::RenderViewFlagBit_SpotShadow);
    CHECK(bridge.views[3].flags == smvk::RenderViewFlagBit_PointShadow);
    CHECK(std::abs(bridge.views[1].cull.inwardPlanes[0].w - 3.0f) < 1e-5f);
    CHECK(std::abs(bridge.views[1].raster.relativeViewProjection[3][0] - 2.0f) < 1e-5f);
    CHECK(glm::length(tour::JoinDoubleFloat(bridge.views[1].raster.origin) -
                      glm::dvec3(2.0, 0.0, 0.0)) < 1e-5);

    // A disabled swept-contribution plane must stay fail-open when rebased.
    smvk::RenderView swept{};
    swept.m_viewProjectionMatrix = vp;
    for (uint32_t i = 0; i < 6; ++i)
        swept.m_viewPlanes[i] = source.Get(1).m_viewPlanes[i];
    swept.m_viewPlanes[0] = glm::vec4(0.0f);
    const auto packed = MakeGpuSceneRenderView(swept, 1u, glm::dvec3(2.0, 0.0, 0.0));
    CHECK(packed.valid);
    CHECK(packed.cull.inwardPlanes[0].w > 1e20f);
}

} // namespace
void CheckGpuVisibilityFrameAbi() {
    // The P0 GPU-output ABI (#372, gpu_visibility_frame.h). Sizes and
    // offsets must stay GPU-ABI stable: these structs cross the CPU/GPU
    // boundary by byte-copy, so any member reorder shifts the HLSL mirror.
    CHECK(sizeof(GpuVisibilityCounters) == 16);
    CHECK(sizeof(GpuVisibilityView) == 16);
    CHECK(sizeof(GpuVisibilityFrame) == 16);
    CHECK(offsetof(GpuVisibilityCounters, activeViewMask) == 0);
    CHECK(offsetof(GpuVisibilityCounters, frontierPeak) == 4);
    CHECK(offsetof(GpuVisibilityCounters, overflowBits) == 8);
    CHECK(offsetof(GpuVisibilityCounters, epoch) == 12);
    CHECK(offsetof(GpuVisibilityView, firstRange) == 0);
    CHECK(offsetof(GpuVisibilityView, rangeCount) == 4);
    CHECK(offsetof(GpuVisibilityView, candidateCount) == 8);
    CHECK(offsetof(GpuVisibilityView, viewId) == 12);
    CHECK(offsetof(GpuVisibilityFrame, epoch) == 0);
    CHECK(offsetof(GpuVisibilityFrame, viewCount) == 4);
    CHECK(offsetof(GpuVisibilityFrame, rangeCapacity) == 8);
    CHECK(offsetof(GpuVisibilityFrame, candidateCapacity) == 12);
    CHECK(GpuVisibilityMaxViews <= 32u);
    // Trivially copyable: the structs cross the boundary by byte-copy, never
    // through constructors or non-trivial destructors.
    CHECK(std::is_trivially_copyable_v<GpuVisibilityCounters>);
    CHECK(std::is_trivially_copyable_v<GpuVisibilityView>);
    CHECK(std::is_trivially_copyable_v<GpuVisibilityFrame>);
}

static void CheckPointFaceBudget() {
    std::vector<smvk::ForwardPlusLight> lights(5);
    for (unsigned i = 0; i < lights.size(); ++i) {
        auto& light = lights[i];
        light.type = smvk::kForwardPlusPoint;
        light.flags = smvk::kForwardPlusFlag_CastShadow;
        light.intensity = float(5 - i);
        light.position = glm::vec3(0, 0, 1);
        light.range = 2.f;
    }
    const auto select = [&](uint32_t count) {
        return smvk::SelectPointShadowCasters(lights, glm::mat4(1), glm::vec3(0), 30.f, count, 1.f);
    };
    auto full = select(12);
    CHECK(full.size() == 2 && full[0].lightIndex == 0 && full[1].lightIndex == 1);
    lights[0].flags |= 63 << 8; // strongest light explicitly disabled
    lights[1].flags |= 3 << 8;  // four faces
    lights[2].flags |= 1 << 8;  // five faces
    lights[4].flags |= 7 << 8;  // three fit after skipping the next complete cube
    auto mixed = select(12);
    CHECK(mixed.size() == 3 && mixed[0].lightIndex == 1 && mixed[1].lightIndex == 2 &&
          mixed[2].lightIndex == 4);
    CHECK(select(1).size() == 1);
    CHECK(select(0).empty());

    // A one-tile shortfall must never leave a partial, misindexed cube.
    lights.resize(1);
    for (uint32_t mask = 0; mask < 64; ++mask) {
        lights[0].flags = smvk::kForwardPlusFlag_CastShadow | int32_t((mask ^ 63u) << 8);
        for (uint32_t budget = 0; budget <= 6; ++budget) {
            const auto result =
                smvk::SelectPointShadowCasters(lights,
                                               glm::mat4(1),
                                               glm::vec3(0),
                                               30.f,
                                               1,
                                               1.f,
                                               std::allocator<smvk::SpotShadowCandidate>{},
                                               budget);
            CHECK(result.size() == size_t(mask && uint32_t(std::popcount(mask)) <= budget));
        }
    }
}

static void CheckMotionRowRanges() {
    using Rows = tour::gpu_scene::MotionRowRange;
    const uint32_t actors[] = {109, 106, 108, 107, 108};
    auto changed = Rows::Changed(actors, 200000);
    CHECK(changed.first == 106 && changed.end == 110);
    Rows flights[2];
    for (auto& pending : flights)
        pending.Include(changed);
    flights[0] = {};
    for (auto& pending : flights)
        pending.Include({7, 9});
    CHECK(flights[0].ForUpload(200000, true).end == 9);
    const auto delayed = flights[1].ForUpload(200000, true);
    CHECK(delayed.first == 7 && delayed.end == 110);
    CHECK(flights[1].ForUpload(200000, false).end == 200000);
    CHECK(flights[1].ForUpload(100, true).first == 0);
    CHECK(Rows::Changed({}, 37).end == 37);
    CHECK(Rows::Changed(actors, 16).first == 0);
}

int main() {
    CheckMotionRowRanges();
    CheckPointFaceBudget();
    CheckDoubleView();
    CheckInstancePlaneReach();
    CheckGpuSceneCloseupDither();
    CheckMalformedDoubleFrusta();
    CheckStableCompaction();
    CheckIndirectAndAuthoritativeView();
    CheckSubmeshWorkExpansion();
    CheckProjectedErrorWorkSelection();
    CheckRasterPsoBins();
    CheckLegacyRebasing();
    CheckOrthographicShadowTexelScale();
    CheckGpuSceneRenderViews();
    CheckGpuVisibilityFrameAbi();
    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
