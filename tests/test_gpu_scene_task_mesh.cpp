// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Renderer/gfx_types.h>
#include <Engine/Renderer/gpu_scene_meshlet_temporal.h>
#include <Engine/Renderer/gpu_scene_render_route.h>
#include <Engine/Renderer/gpu_scene_task_mesh.h>
#include <Engine/Renderer/gpu_scene_task_mesh_abi.h>
#include <Engine/Renderer/gpu_scene_task_mesh_runtime.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

// This must work without an RHI or a single byte left in the index heap.
static void TestVisibilityOnlyFlights() {
    tour::State state{};
    smvk::RenderView view{};
    constexpr uint32_t flights = smvk::limits::MaxFramesInFlight;
    const auto begin = [&](uint32_t flight, uint32_t extent) {
        return tour::BeginVisibilityView(
            state, view, glm::vec3(0), tour::CullFlagBit_HzbOcclusion, flight, extent, extent);
    };
    for (uint32_t i = 0; i < 2 * flights; ++i) {
        const uint32_t flight = i % flights;
        tour::BeginFrame(state);
        CHECK(begin(flights, 128) == UINT32_MAX);
        CHECK(tour::ViewCount(state) == 0);
        CHECK(begin(flight, 128 + i) == 0);
        CHECK(state.views.size() == 1 && state.temporals.size() == 1);
        CHECK(state.views[0].width == 128 + i);
        auto& current = tour::Hiz(state, 0);
        CHECK(&current == &state.temporals[0].hiz[flight]);
        CHECK(current.width == (i < flights ? 0u : 128u + i - flights));
        current.width = 128 + i;
        CHECK(state.views[0].filteredAllocBits[flight] == 0);
        CHECK(state.views[0].batchBuffers[flight].empty());
        CHECK(state.views[0].indirectBuffers[flight].empty());
        CHECK(state.views[0].keptBuffers[flight].empty());
    }
}

int main() {
    TestVisibilityOnlyFlights();
    using namespace tour::gpu_scene;
    {
        const TaskDepthCoverage complete{true, true, true};
        CHECK(complete.CoversAllGpuGeometry());
        CHECK(complete.CanMatchMaskedDepth(true, false, true));
        CHECK(!complete.CanMatchMaskedDepth(false, false, true)); // depth-only
        CHECK(!complete.CanMatchMaskedDepth(true, true, true));   // MSAA
        CHECK(!complete.CanMatchMaskedDepth(true, false, false)); // debug
        for (auto incomplete : {TaskDepthCoverage{},
                                TaskDepthCoverage{false, true, true},
                                TaskDepthCoverage{true, false, true}}) {
            CHECK(!incomplete.CoversAllGpuGeometry());
            CHECK(!incomplete.CanMatchMaskedDepth(true, false, true));
        }
        // A missing indexed suffix prevents skipping whole-scene motion
        // replay, even when the meshlet cutouts alone can match depth.
        const TaskDepthCoverage meshletsOnly{true, true, false};
        CHECK(!meshletsOnly.CoversAllGpuGeometry());
        CHECK(meshletsOnly.CanMatchMaskedDepth(true, false, true));
    }
    {
        static_assert(kTaskRasterClasses == kPsoPrefixClasses);
        static_assert(kTaskWorkBlockSize == 256);
        CHECK(TaskMeshRangeBytes(1) == 48);
        CHECK(TaskMeshRangeBytes(4096) == 65568);
        TaskMeshInputs inputs{};
        inputs.workCapacity = 699839;
        inputs.worstMeshlets = 1024;
        CHECK(TaskMeshRuntime::GroupCapacity(inputs) == 0);
        inputs.totalGroups = 6152050; // 32x32 Bistro, beyond the old key table
        CHECK(TaskMeshRuntime::GroupCapacity(inputs) == inputs.totalGroups);
        inputs.totalGroups = TaskMeshRuntime::MaxTaskGroups;
        CHECK(TaskMeshRuntime::GroupCapacity(inputs) == TaskMeshRuntime::MaxTaskGroups);
        ++inputs.totalGroups;
        CHECK(TaskMeshRuntime::GroupCapacity(inputs) == 0);
        inputs.worstMeshlets = 33;
        CHECK(TaskMeshRuntime::GroupCapacity(inputs) == 2 * inputs.workCapacity);
        // A reordered group's previous mask predicts depth work only.
        // Every newly visible bit still reaches Main and motion this frame.
        constexpr uint32_t previous = 0x80000005u, candidates = 0x8000000eu;
        using Phase = MeshletTemporalPhase;
        uint32_t seed = 0, remainder = 0, replay = 0;
        for (uint32_t lane = 0; lane < 32; ++lane) {
            const uint32_t bit = 1u << lane;
            const bool marked = (previous & bit) != 0;
            const bool candidate = (candidates & bit) != 0;
            const bool hidden = lane == 2;
            const bool visible = TaskMeshletEntersHistory(candidate, hidden);
            auto emit = [&](Phase phase) {
                return TemporalMeshletSurvives(phase, marked, visible, candidate, hidden) ? bit
                                                                                          : 0u;
            };
            seed |= emit(Phase::Seed);
            remainder |= emit(Phase::Remainder);
            replay |= emit(Phase::Main);
        }
        CHECK(seed == 0x80000004u && remainder == 0xau);
        CHECK((seed & remainder) == 0);
        CHECK(((seed | remainder) & replay) == replay);
        CHECK(replay == 0x8000000au);
    }
    TaskMeshGpuPush packet{};
    packet.prefix = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(kTaskMeshPrefixOffset == 0u);
    CHECK(kTaskMeshTailOffset == 192u);
    CHECK(kTaskMeshTailSize == 48u);
    CHECK(sizeof(packet.prefix) == 64u);
    CHECK(offsetof(TaskMeshGpuPush, prefix) == kTaskMeshTailSize);
    CHECK(packet.prefix.work == 1u && packet.prefix.rasterView == 8u);
    TaskMeshletPlan plan;
    CHECK(TaskMeshletPlan::Build({}, {}, 0u, plan));
    std::array<MeshletRange, 6> ranges{{{100u, 32u, false},
                                        {200u, 33u, false},
                                        {0u, 0u, true},
                                        {400u, 1u, false},
                                        {0xffffffffu, 2u, false},
                                        {900u, 1025u, false}}};
    std::array<uint32_t, 6> classes{{0u, 1u, 2u, 3u, 0u, 2u}};
    CHECK(TaskMeshletPlan::Build(ranges, classes, 37u, plan));
    CHECK(plan.classes[0].size() == 1u);
    CHECK(plan.classes[1].size() == 2u);
    CHECK(plan.classes[2].size() == 33u);
    CHECK(plan.classes[2].front().workSlot == 5u);
    CHECK(plan.classes[2].front().firstCluster == 900u);
    CHECK(plan.classes[2].back().firstCluster == 900u + 32u * 32u);
    CHECK(plan.classes[2].back().clusterCount == 1u);
    CHECK(plan.classes[3].size() == 1u);
    CHECK(plan.classes[0][0].workSlot == 0u);
    CHECK(plan.classes[0][0].firstCluster == 100u);
    CHECK(plan.classes[0][0].clusterCount == 32u);
    CHECK(plan.classes[1][0].workSlot == 1u);
    CHECK(plan.classes[1][0].clusterCount == 32u);
    CHECK(plan.classes[1][1].firstCluster == 232u);
    CHECK(plan.classes[1][1].clusterCount == 1u);
    CHECK(plan.classes[3][0].workSlot == 3u);
    CHECK((plan.indexedFallbackWork == std::vector<uint32_t>{2u, 4u}));

    auto before = plan;
    CHECK(!TaskMeshletPlan::Build(ranges, classes, 36u, plan));
    CHECK(plan.classes[1].size() == before.classes[1].size());
    CHECK(plan.indexedFallbackWork == before.indexedFallbackWork);
    std::array<uint32_t, 5> wrongClassCount{{0u, 1u, 2u, 3u, 0u}};
    CHECK(!TaskMeshletPlan::Build(ranges, wrongClassCount, 10u, plan));
    CHECK(plan.classes[0].size() == before.classes[0].size());

    // Submeshes larger than 1024 meshlets remain eligible: 4096 / 32 groups.
    std::array<MeshletRange, 1> large{{{17u, 4096u, false}}};
    std::array<uint32_t, 1> largeClass{{2u}};
    CHECK(TaskMeshletPlan::Build(large, largeClass, 128u, plan));
    CHECK(plan.classes[2].size() == 128u);
    CHECK(plan.classes[2].back().firstCluster == 17u + 127u * 32u);
    CHECK(plan.classes[2].back().clusterCount == 32u);
    CHECK(!TaskMeshletPlan::Build(large, largeClass, 127u, plan));
    // Transactional capacity gate: the 128-group plan above survives.
    CHECK(plan.classes[2].size() == 128u);
    // Large uint32 counts cannot overflow the ceil-div computation, and
    // capacity failure must leave the previous successful result intact.
    std::array<MeshletRange, 1> huge{{{0u, 0xffffffffu, false}}};
    CHECK(!TaskMeshletPlan::Build(huge, largeClass, 128u, plan));
    CHECK(plan.classes[2].size() == 128u);
    // Canonical work gets one backend, including fallbacks and BLEND.
    for (uint32_t cls = 0; cls != 4; ++cls) {
        const auto alpha = cls >= 2 ? RasterAlphaMode::Mask : RasterAlphaMode::Opaque;
        const bool twoSided = (cls & 1u) != 0u;
        const auto mesh = SelectRasterRoute(alpha, twoSided, {true, true, true, true});
        CHECK(mesh.backend == RasterBackend::TaskMesh);
        CHECK(mesh.opaqueRasterClass == cls);
        const auto indexed = SelectRasterRoute(alpha, twoSided, {true, false, true, false});
        CHECK(indexed.backend == RasterBackend::IndexedFallback);
        CHECK(indexed.opaqueRasterClass == cls);
        CHECK(SelectRasterRoute(alpha, twoSided, {false, true, true, true}).backend ==
              RasterBackend::LegacyCompatibility);
        CHECK(SelectRasterRoute(alpha, twoSided, {true, false, false, true}).backend ==
              RasterBackend::LegacyCompatibility);
    }
    CHECK(SelectRasterRoute(RasterAlphaMode::Blend, false, {true, true, true, false}).backend ==
          RasterBackend::LegacyCompatibility);
    CHECK(SelectRasterRoute(RasterAlphaMode::Blend, true, {true, true, true, true}).backend ==
          RasterBackend::Transparent);
    CHECK(SelectRasterRoute(RasterAlphaMode::Blend, true, {true, true, true, true})
              .opaqueRasterClass == kNoOpaqueRasterClass);
    // A stable meshlet identity is slot + generation + cluster, never
    // transient work slot. Seed and remainder are disjoint by construction.
    constexpr MeshletTemporalKey first{42u, 7u, 120u};
    constexpr MeshletTemporalKey nextGeneration{42u, 8u, 120u};
    CHECK(!(first == nextGeneration));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Seed, true, false, true, false));
    CHECK(!TemporalMeshletSurvives(MeshletTemporalPhase::Remainder, true, false, true, false));
    CHECK(!TemporalMeshletSurvives(MeshletTemporalPhase::Seed, false, false, true, false));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Remainder, false, false, true, false));
    CHECK(!TemporalMeshletSurvives(MeshletTemporalPhase::Remainder, false, false, true, true));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::None, false, false, true, true));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Main, true, true, true, false));
    // A seed hidden this frame leaves history, then can reappear immediately
    // via the remainder. Neither Main nor motion needs to read Hi-Z again.
    const bool hidden = TaskMeshletEntersHistory(true, true);
    CHECK(!hidden);
    CHECK(!TemporalMeshletSurvives(MeshletTemporalPhase::Main, true, hidden, true, true));
    CHECK(!TemporalMeshletSurvives(MeshletTemporalPhase::Seed, hidden, false, true, false));
    const bool exposed = TaskMeshletEntersHistory(true, false);
    CHECK(exposed);
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Remainder, hidden, exposed, true, false));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Main, hidden, exposed, true, false));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Seed, exposed, false, true, false));
    CHECK(!TaskMeshletEntersHistory(false, false));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Main, true, false, true, true, true));
    CHECK(!TemporalMeshletSurvives(MeshletTemporalPhase::Main, false, false, true, false));
    CHECK(TemporalMeshletSurvives(MeshletTemporalPhase::Main, false, false, true, false, true));
    return 0;
}
