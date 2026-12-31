// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// world_entity_tests: cluster unload + dynamic-cluster contracts.
// GPU-less: clusters are built as pure value worlds (scene nodes + light
// pools — no uploads, ctx nullptr); resolve/unload never touch the GPU.
//
// Hand-rolled runner (same conventions as test_assets): each check prints
// PASS/FAIL, the process exits nonzero on any failure.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <Engine/App/RenderPoseSnapshot.h>
#include <Engine/App/animator.h>
#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/touranim.h>
#include <Engine/Renderer/WorldRenderTiming.h>
#include <Engine/Renderer/local_shadow_cull.h>
#include <Engine/Renderer/skin_output_span.h>
#include <Engine/Scene/scene.h>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << std::endl;
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << std::endl;
    }
}

void TestLocalShadowCandidates() {
    // Leaf order differs from draw order. Only the near and grazing leaves
    // touch this local light. Dynamic and faded rows still need leaf tests.
    tour::World w;
    auto& scene = w.m_hierarchy;
    scene.hierarchy.resize(6);
    scene.staticNode = {1, 1, 0, 1, 1, 1};
    for (uint32_t node : {5u, 3u, 2u, 1u, 0u, 4u}) {
        tour::World::RenderItem item{};
        item.node = node;
        item.psoClass = node == 5 ? 0 : node == 4 ? 16 : node <= 1 ? 10 : 8;
        w.drawItems.push_back(item);
    }
    w.RebuildPsoBinOffsets();
    w.staticBvhValid_ = true;
    w.staticBvhPageRoots_ = {0, 1, 2};
    w.staticBvh_.primIndices = {0, 1, 2};
    w.staticBvh_.primToNode = {0, 1, 3};
    for (uint32_t i = 0; i < 3; ++i) {
        const float x = i == 0 ? 1.f : i == 1 ? 100.f : -1.f;
        w.staticBvh_.nodes.push_back({{{x, 0.f, 0.f}, {x + 1.f, 1.f, 1.f}}, i, 1u});
    }
    smvk::RenderView view{};
    view.m_viewPlanes[0] = {1, 0, 0, 0};
    view.m_viewPlanes[1] = {-1, 0, 0, 4};
    auto collect = [&](const smvk::RenderView* v) {
        std::vector<uint32_t> result;
        tour::VisitDirectShadowCasters(w, v, [&](const auto& item, bool masked) {
            result.push_back(item.node + (masked ? 10u : 0u));
        });
        return result;
    };
    const std::vector<uint32_t> all{3, 2, 1, 0, 13, 12, 11, 10};
    const std::vector<uint32_t> local{3, 2, 0, 13, 12, 10};
    view.m_renderViewFlags = smvk::RenderViewFlagBit_SpotShadow;
    Check(collect(&view) == local, "local-shadow.spot-order-dynamic-and-grazing");
    view.m_renderViewFlags = smvk::RenderViewFlagBit_PointShadow;
    Check(collect(&view) == local, "local-shadow.point-face");
    view.m_renderViewFlags = smvk::RenderViewFlagBit_ShadowCascade;
    Check(collect(&view) == all && collect(nullptr) == all, "local-shadow.other-views");
    view.m_renderViewFlags = smvk::RenderViewFlagBit_SpotShadow;
    w.InvalidateStaticBvh();
    Check(collect(&view) == all && !w.HasStaticBvh(), "local-shadow.missing-tree-falls-back");

    // Editable source with no baked BVH. Draw 2 is dynamic, draw 3 has a
    // deferred LOD in the cone and draw 4 lacks bounds (keep it).
    scene.globalTransform.assign(6, glm::mat4(1.f));
    w.lodChains.resize(6);
    for (auto& item : w.drawItems) {
        item.mesh = item.node;
        auto& level = w.lodChains[item.mesh].levels.emplace_back();
        level.boundsKnown = true;
        level.boundsMin = {100, 0, 0};
        level.boundsMax = {101, 1, 1};
    }
    w.lodChains[0].levels.front().boundsKnown = false;
    scene.globalTransform[2][3].x = -99.f;
    auto& sibling = w.lodChains[1].levels.emplace_back();
    sibling.boundsKnown = true;
    sibling.resident = false;
    sibling.boundsMin = {0, 0, 0};
    sibling.boundsMax = {1, 1, 1};
    tour::LocalShadowCandidates cache;
    auto rows = [&] {
        cache.prepare(w, 1, view);
        return *cache.find(1);
    };
    using Rows = std::vector<uint32_t>;
    Check(!cache.find(1) && rows() == Rows{2, 3, 4}, "local-shadow.source.dynamic-lod-missing");
    Check(rows() == Rows{2, 3, 4}, "local-shadow.reuse");
    scene.globalTransform[2][3].x = 0.f;
    ++scene.globalTransformRevision;
    Check(rows() == Rows{3, 4}, "local-shadow.moved");
    w.lodChains[1].levels.pop_back();
    w.InvalidateMeshBounds();
    Check(rows() == Rows{4}, "local-shadow.geometry");
    std::swap(w.drawItems[1], w.drawItems[4]);
    ++w.gpuSceneTopologyRevision;
    Check(rows() == Rows{1}, "local-shadow.reordered");
    view.m_viewPlanes[1].w = 110;
    Check(rows() == Rows{1, 2, 3, 4}, "local-shadow.moved-lamp");
    cache.prepare(w, 2, view);
    view.m_viewPlanes[1].w = 4;
    Check(rows() == Rows{1} && *cache.find(2) == Rows{1, 2, 3, 4},
          "local-shadow.independent-faces");

    // Two material draws on one actor, a second moving actor, and a
    // transform with no draw. Only the narrow light changes membership.
    w.drawItems[2].node = 2;
    w.drawItems[3].node = 2;
    ++w.gpuSceneTopologyRevision;
    auto wide = view;
    wide.m_viewPlanes[1].w = 110.f;
    cache.prepare(w, 2, wide);
    Check(rows() == Rows{1}, "local-shadow.before-refit");
    scene.globalTransform[2][3].x = -99.f;
    scene.globalTransform[3][3].x = -99.f;
    scene.gpuSceneGlobalChanges = {2, 3, 5};
    scene.globalTransformRevision += 3;
    Check(cache.refreshTransforms(w) && *cache.find(1) == Rows{1, 2, 3, 4} &&
              *cache.find(2) == Rows{1, 2, 3, 4},
          "local-shadow.refit-duplicate-draws-in-order");
    scene.gpuSceneGlobalChanges = {2};
    for (int step = 0; step < 20; ++step) {
        scene.globalTransform[2][3].x = -120.f + 8.f * step;
        ++scene.globalTransformRevision;
        Check(cache.refreshTransforms(w), "local-shadow.incremental");
        tour::LocalShadowCandidates reference;
        reference.prepare(w, 1, view);
        reference.prepare(w, 2, wide);
        Check(rows() == *reference.find(1) && *cache.find(2) == *reference.find(2),
              "local-shadow.refit-matches-full-rebuild");
    }
    scene.globalTransform[2][3].x = -99.f;
    scene.globalTransformRevision += 2;
    Check(!cache.refreshTransforms(w) && rows() == Rows{1, 2, 3, 4},
          "local-shadow.incomplete-journal-rebuild");
    ++scene.globalTransformRevision;
    w.InvalidateMeshBounds();
    Check(!cache.refreshTransforms(w), "local-shadow.bounds-change-rebuild");
}

// A point light + a root node carrying it, both in the CLUSTER's own scene
// (the honest route: a later ResolveAndFixup folds them into the merged
// world — the cluster-scene light table stores the CLUSTER-LOCAL pool
// index, the resolve remap rewrites it to the world lightLocations index).
tour::WorldPageLightHandle AddLight(tour::WorldPage& cl, const char* name, float intensity) {
    ::tour::SceneLight def{};
    def.type = ::tour::SceneLight::Type::Point;
    def.intensity = intensity;
    def.name = name;
    auto handle = cl.CreateLight(def);
    const int node = addNode(cl.m_hierarchy, -1, 0);
    SetLight(cl.m_hierarchy, uint32_t(node), handle.index());
    return handle;
}

// True when any world light location points into `cluster`.
bool WorldHasLightFrom(const tour::World& w, const tour::WorldPage* cluster) {
    for (const auto& loc : w.lightLocations)
        if (loc.cluster == cluster)
            return true;
    return false;
}

void TestAffineBounds() {
    const auto empty = tour::Aabb::empty().transformed(glm::mat4(1.f));
    Check(empty.mn.x > empty.mx.x, "bounds.empty");
    const tour::Aabb asymmetric{{-2.125f, -3.25f, -.0625f}, {1.5f, 4.f, 7.3125f}};
    bool match = true;
    // All signs of the 3x3 block, with shear, translations on both sides
    // of the origin and a collapsed axis. Binary fractions keep the oracle
    // independent of compiler multiply-add contraction.
    for (unsigned mask = 0; mask < 512; ++mask) {
        glm::mat4 model(1.f);
        for (int j = 0; j < 9; ++j) {
            float v = float(2 * j + 1) / 32.f;
            model[j / 3][j % 3] = (mask & (1u << j)) ? -v : v;
        }
        if (mask % 5 == 0)
            model[2] = glm::vec4(0.f);
        model[3] = {15493.25f, -2798.5f, -19832.75f, 1.f};
        auto reference = tour::Aabb::empty();
        for (int i = 0; i < 8; ++i) {
            const auto corner = glm::vec4(i & 1 ? asymmetric.mx.x : asymmetric.mn.x,
                                          i & 2 ? asymmetric.mx.y : asymmetric.mn.y,
                                          i & 4 ? asymmetric.mx.z : asymmetric.mn.z,
                                          1.f);
            reference.expand(glm::vec3(model * corner));
        }
        const auto box = asymmetric.transformed(model);
        match &= reference.mn == box.mn && reference.mx == box.mx;
    }
    Check(match, "bounds.affine-mirrored-sheared-island");
    // A centimetre-sized sliver well away from the origin. Computing a
    // centre and adding the half-width loses an endpoint here.
    const tour::Aabb thin{{0.f, 0.f, 0.f}, {.009f, 1.f, 2.f}};
    glm::mat4 m(1.f);
    m[3].x = 18000.f;
    auto b = thin.transformed(m);
    Check(b.mn.x == m[3].x && b.mx.x == m[3].x + thin.mx.x, "bounds.thin-at-18km");
}

void TestRenderFlagLists() {
    tour::World world;
    constexpr uint32_t solid = tour::IteratorFlagBit_Renderable | tour::IteratorFlagBit_Opaque |
                               tour::IteratorFlagBit_StaticVertexFmt;
    constexpr uint32_t mask = tour::IteratorFlagBit_Masked;
    constexpr uint32_t extra = 1u << 31;
    world.itemFlags = {solid | mask,
                       solid,
                       solid | mask | extra,
                       0,
                       solid | extra,
                       tour::IteratorFlagBit_Renderable,
                       solid};
    using Ids = std::vector<uint32_t>;
    const auto& all = world.ItemIndicesFor(solid);
    const auto& plain = world.ItemIndicesFor(solid, mask);
    Check(plain == Ids{1, 4, 6}, "flags.exclude-mask-in-draw-order");
    Check(all == Ids{0, 1, 2, 4, 6} && &all == &world.ItemIndicesFor(solid, 0),
          "flags.include-mask-cache-independent");
    Check(world.ItemIndicesFor(solid, extra | mask) == Ids{1, 6} &&
              world.ItemIndicesFor(solid | extra, mask) == Ids{4} &&
              world.ItemIndicesFor(0, solid | extra) == Ids{3},
          "flags.multi-bit-high-bit-and-no-required");
    Check(world.ItemIndicesFor(solid | mask, mask).empty() &&
              &plain == &world.ItemIndicesFor(solid, mask),
          "flags.contradiction-and-reuse");
    world.itemFlags[0] = solid;
    world.itemFlags[1] |= mask;
    world.flagLists.clear();
    Check(world.ItemIndicesFor(solid, mask) == Ids{0, 4, 6},
          "flags.same-size-material-edit-rebuilds-order");
}

void TestSelectionBounds() {
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    tour::World world;
    auto& scene = world.m_hierarchy;
    const auto root = tour::addNode(scene, -1, 0);
    const auto group = tour::addNode(scene, root, 1);
    const auto child = tour::addNode(scene, group, 2);
    const auto sibling = tour::addNode(scene, root, 1);
    const auto handle = page->staticMeshes.create(tour::StaticMesh{});
    world.meshLocations.push_back({page.get(), handle});
    auto* mesh = page->staticMeshes.get(handle);
    Check(mesh && scene.globalTransform.size() == 4, "selection.fixture");
    if (!mesh || scene.globalTransform.size() != 4)
        return;
    auto& g = mesh->geometry;
    g.aabbMin = {-1, -2, -3};
    g.aabbMax = {3, 4, 5};
    tour::SetMesh(scene, child, 0);
    tour::SetMesh(scene, sibling, 0);
    const glm::mat4 frame{{0, 1, 0, 0}, {-1, 0, 0, 0}, {0, 0, 1, 0}, {40, 0, 0, 1}};
    const glm::mat4 shear{{-2, 0, 0, 0}, {1, 1, 0, 0}, {0, 0, 2, 0}, {0, 5, 0, 1}};
    scene.globalTransform[group] = frame;
    scene.globalTransform[child] = frame * shear;
    scene.globalTransform[sibling][3].x = 1000;
    auto bounds = world.ComputeSubtreeBounds(group);
    Check(bounds.local.mn == glm::vec3(-8, 3, -6) && bounds.local.mx == glm::vec3(6, 9, 10),
          "selection.local.mirrored-shear");
    Check(bounds.world.mn == glm::vec3(31, -8, -6) && bounds.world.mx == glm::vec3(37, 6, 10),
          "selection.oriented.excludes-sibling");
    const auto env = world.ComputeSceneBounds();
    scene.globalTransform[child][3].x += 10;
    ++scene.globalTransformRevision;
    Check(env.mn.x == 31 && world.ComputeLiveSceneBounds().mn.x == 41 &&
              world.ComputeSceneBounds().mn.x == 31,
          "framing.live-motion-preserves-environment");
    bounds = world.ComputeSubtreeBounds(group);
    Check(bounds.world.mn.x == 41 && bounds.local.mn.y == -7, "selection.after-transform");
    g.aabbMax.y = 6;
    world.InvalidateMeshBounds();
    Check(world.ComputeSubtreeBounds(group).world.mn.x == 39, "selection.after-remesh");
    Check(world.ComputeLiveSceneBounds().mn.x == 39 && world.ComputeSceneBounds().mn.x == 39,
          "framing.both-caches-after-remesh");
    scene.globalTransform[group][0] = glm::vec4(0);
    ++scene.globalTransformRevision;
    bounds = world.ComputeSubtreeBounds(group);
    Check(bounds.local.mn.x > bounds.local.mx.x && bounds.world.mn.x == 39,
          "selection.singular.world-only");
    tour::RemoveMesh(scene, child);
    ++world.gpuSceneTopologyRevision;
    bounds = world.ComputeSubtreeBounds(group);
    Check(bounds.world.mn.x > bounds.world.mx.x, "selection.empty-after-delete");
    Check(world.ComputeLiveSceneBounds().mn.x == 999, "framing.after-delete");
    scene.globalTransform[sibling][3].x = 90;
    world.InvalidateStaticBvh();
    Check(world.ComputeLiveSceneBounds().mn.x == 89 && world.ComputeSceneBounds().mn.x == 89,
          "framing.explicit-world-invalidation");
    tour::RemoveMesh(scene, sibling);
    auto empty = world.ComputeLiveSceneBounds();
    Check(empty.mn.x > empty.mx.x, "framing.empty-table");
}

void TestUnloadAndDynamicCluster() {
    tour::World w;

    // Two "pak" clusters, each carrying one light.
    auto a = std::make_unique<tour::WorldPage>(nullptr);
    tour::WorldPage* ap = a.get();
    AddLight(*a, "a_light", 100.0f);
    w.RegisterPage(std::move(a));
    auto b = std::make_unique<tour::WorldPage>(nullptr);
    tour::WorldPage* bp = b.get();
    AddLight(*b, "b_light", 200.0f);
    w.RegisterPage(std::move(b));

    // A runtime-created entity in the dynamic cluster.
    tour::WorldPage& dyn = w.EnsureDynamicPage(nullptr);
    Check(dyn.isDynamic, "dyn.flag");
    AddLight(dyn, "dyn_light", 300.0f);

    // Idempotent: the same cluster comes back.
    Check(&w.EnsureDynamicPage(nullptr) == &dyn, "dyn.idempotent");
    Check(w.pages.size() == 3, "dyn.count");

    w.ResolveAndFixup_pages();
    Check(w.lightLocations.size() == 3, "resolve.lights");
    Check(WorldHasLightFrom(w, ap) && WorldHasLightFrom(w, bp) && WorldHasLightFrom(w, &dyn),
          "resolve.clusters");

    // Unload one pak cluster: its entities vanish, the rest survive.
    w.UnloadCluster(*ap);
    Check(w.pages.size() == 2, "unload.count");
    Check(w.lightLocations.size() == 2, "unload.lights");
    Check(!WorldHasLightFrom(w, ap), "unload.a.gone");
    Check(WorldHasLightFrom(w, bp) && WorldHasLightFrom(w, &dyn), "unload.survivors");

    // The merged scene no longer links any node to a light of the unloaded
    // cluster: every light-table row resolves into the surviving table.
    bool linksOk = true;
    for (const ::tour::LightRow& row : w.m_hierarchy.tables.lights)
        linksOk = linksOk && row.light < w.lightLocations.size();
    Check(linksOk, "unload.links.remap");

    // Unloading the dynamic cluster is refused (runtime state).
    w.UnloadCluster(dyn);
    Check(w.pages.size() == 2, "unload.dyn.refused");
    Check(w.lightLocations.size() == 2, "unload.dyn.lights.intact");

    // Unregister detaches the other pak cluster (alive, re-parentable) and
    // rebuilds over the survivors: only the dynamic light remains.
    auto detached = w.UnregisterPage(*bp);
    Check(detached != nullptr && detached.get() == bp && detached->world == nullptr,
          "unregister.detached");
    Check(w.pages.size() == 1, "unregister.count");
    Check(w.lightLocations.size() == 1 && WorldHasLightFrom(w, &dyn), "unregister.lights");

    // Unregistering the dynamic cluster is refused too.
    Check(w.UnregisterPage(dyn) == nullptr, "unregister.dyn.refused");
    Check(w.pages.size() == 1, "unregister.dyn.count.intact");
}

// ::tour::config::Runtime audio-source entities (the gameplay-handle surface —
// ::tour::World::SpawnAudioSource/DestroyAudioSource + the AudioSourceHandle
// registry; GPU-less, headless): spawn → rows + nodes + a live
// handle; resolve → the handle STAYS, the internal node remaps
// (the entity-model contract); destroy → the generation bump
// invalidates every stale copy; the rows drop.
void TestAudioSourceEntities() {
    tour::World w;

    ::tour::SceneAudioSource def{};
    def.volume = 0.8f;
    def.minDistance = 2.0f;
    def.playOnLoad = true;
    def.sounds.push_back(
        ::tour::AudioSoundRef{"Bells", "content/audio/bells.wav", 0x4000, 1.0f, true});

    const glm::mat4 frame = glm::translate(glm::mat4(1.0f), glm::vec3(3.0f, 4.0f, 5.0f));
    Check(!w.SpawnAudioSource(frame, 0, def), "audio.nonroot-parent-refused");
    smvk::AudioSourceHandle h = w.SpawnAudioSource(frame, UINT32_MAX, def);
    Check(bool(h) && h.Index() == 0 && h.Generation() == 1, "audio.spawn-handle");
    Check(w.IsAudioSourceAlive(h), "audio.spawn-alive");
    // The durable row (dynamic cluster's own scene) + the merged
    // mirror both carry the payload.
    tour::WorldPage& dyn = w.EnsureDynamicPage(nullptr);
    Check(dyn.m_hierarchy.tables.audioSources.size() == 1 &&
              w.m_hierarchy.tables.audioSources.size() == 1,
          "audio.spawn-rows");
    const uint32_t mergedNode = w.AudioSourceNode(h);
    Check(mergedNode != UINT32_MAX && w.m_hierarchy.tables.audioSources[0].source.volume == 0.8f,
          "audio.spawn-mirror-payload");

    // A second spawn reuses nothing yet; destroying both then spawning
    // reuses the freed slot with a BUMPED generation.
    smvk::AudioSourceHandle h2 = w.SpawnAudioSource(glm::mat4(1.0f), UINT32_MAX, def);
    Check(bool(h2) && h2 != h, "audio.second-spawn");

    // Resolve: the durable rows fold in; the HANDLE stays valid and
    // its merged node REMAPS (ids moved).
    w.ResolveAndFixup_pages();
    Check(w.IsAudioSourceAlive(h) && w.IsAudioSourceAlive(h2), "audio.resolve-handles-stay");
    Check(w.m_hierarchy.tables.audioSources.size() == 2, "audio.resolve-folds-rows");
    {
        const uint32_t remapped = w.AudioSourceNode(h);
        Check(remapped != UINT32_MAX, "audio.resolve-node-remaps");
        const ::tour::AudioSourceRow* row = FindAudioSource(w.m_hierarchy, remapped);
        Check(row && row->source.playOnLoad && row->source.sounds.size() == 1 &&
                  row->source.sounds[0].soundId == 0x4000,
              "audio.resolve-row-payload");
        // The world POSE survived the fold (the frame's translate).
        const glm::vec3 t(w.m_hierarchy.globalTransform[remapped][3]);
        Check(std::abs(t.x - 3.0f) < 1e-4f && std::abs(t.y - 4.0f) < 1e-4f &&
                  std::abs(t.z - 5.0f) < 1e-4f,
              "audio.resolve-pose");
    }

    // Destroy h: its rows drop, the generation advances — h is dead,
    // h2 (a different slot) lives.
    const uint32_t hGen = h.Generation();
    Check(w.DestroyAudioSource(h), "audio.destroy");
    Check(!w.IsAudioSourceAlive(h) && !w.DestroyAudioSource(h), // stale destroy refuses
          "audio.destroy-stale-invalid");
    Check(w.IsAudioSourceAlive(h2), "audio.destroy-sibling-lives");
    Check(w.m_hierarchy.tables.audioSources.size() == 1, "audio.destroy-rows-drop");
    // The freed slot re-spawns with the bumped generation.
    smvk::AudioSourceHandle h3 = w.SpawnAudioSource(glm::mat4(1.0f), UINT32_MAX, def);
    Check(h3.Index() == h.Index() && h3.Generation() == hGen + 1,
          "audio.slot-reuse-bumps-generation");
    Check(w.IsAudioSourceAlive(h3) && !w.IsAudioSourceAlive(h),
          "audio.slot-reuse-stale-stays-dead");
    // Foreign/garbage handles never resolve.
    Check(!w.IsAudioSourceAlive(smvk::AudioSourceHandle{}) &&
              !w.DestroyAudioSource(smvk::MakeEntityHandle<smvk::AudioSourceTag>(9999u, 1u)),
          "audio.garbage-handle-refused");
}

// ::tour::config::Runtime MESH entities + the ANIMATOR component (the gameplay-handle
// surface — ::tour::World::SpawnMeshFromNode/DestroyMesh + AddAnimator and the
// playback engine; GPU-less, headless). Pins: the instancing rows +
// the resolve RE-MIRROR (the handle stays, the binding re-establishes),
// the animator's rest capture + track flush into the target cluster
// (poseExternallyDriven), the playback controls (pause/resume/speed/
// wrap), and the attachment cleanup (DestroyMesh kills the animator).
void TestMeshEntitiesAndAnimators() {
    using namespace smvk;
    ::tour::World w;

    // A "pak" cluster: root(0) + a joint child(1) + a mesh node(2),
    // with a 2-joint skeleton (the v1 single-skeleton contract).
    auto a = std::make_unique<tour::WorldPage>(nullptr);
    a->SetOfflineMode(true);
    ::tour::WorldPage* ap = a.get();
    addNode(a->m_hierarchy, -1, 0);                       // 0: root
    const int jointChild = addNode(a->m_hierarchy, 0, 1); // 1
    const int meshNode = addNode(a->m_hierarchy, 0, 1);   // 2
    a->skeleton.joints = {0u, uint32_t(jointChild)};
    a->skeleton.inverseBind = {glm::mat4(1.0f), glm::mat4(1.0f)};
    a->skeleton.root = 0;
    a->hasSkeleton = true;
    const auto mh = a->staticMeshes.create(::tour::StaticMesh{});
    SetMesh(a->m_hierarchy, ::tour::NodeId(meshNode), mh.index());
    ::tour::Material matDef{};
    matDef.rebuildPipeline();
    const auto math = a->materials.create(std::move(matDef));
    SetMaterial(a->m_hierarchy, ::tour::NodeId(meshNode), math.index());
    w.RegisterPage(std::move(a));
    w.ResolveAndFixup_pages();

    // The source node (the merged-scene node carrying the mesh).
    uint32_t sourceNode = UINT32_MAX;
    uint32_t sourceMeshIdx = UINT32_MAX;
    for (const ::tour::MeshRow& row : w.m_hierarchy.tables.meshes) {
        if (row.mesh < w.meshLocations.size() && w.meshLocations[row.mesh].cluster == ap) {
            sourceNode = row.node;
            sourceMeshIdx = row.mesh;
            break;
        }
    }
    Check(sourceNode != UINT32_MAX, "meshent.source-found");

    // Spawn: the entity node + the CROSS-CLUSTER binding (the source
    // cluster owns the mesh; the mirror rows resolve through the world
    // tables).
    const glm::mat4 spawnFrame = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 0.0f, 0.0f));
    Check(!w.SpawnMeshFromNode(sourceNode, spawnFrame, sourceNode) &&
              !w.SpawnMesh(sourceMeshIdx, spawnFrame, sourceNode),
          "meshent.nonroot-parent-refused");
    MeshEntityHandle h = w.SpawnMeshFromNode(sourceNode, spawnFrame, UINT32_MAX);
    Check(bool(h) && w.IsMeshEntityAlive(h), "meshent.spawn-alive");
    const uint32_t entNode = w.MeshEntityNode(h);
    Check(entNode != UINT32_MAX && FindMesh(w.m_hierarchy, entNode) != nullptr &&
              FindMesh(w.m_hierarchy, entNode)->mesh == sourceMeshIdx,
          "meshent.spawn-mirror-row");
    Check(FindMaterial(w.m_hierarchy, entNode) != nullptr, "meshent.spawn-material-row");
    Check(w.MeshEntityMeshIndex(h) == sourceMeshIdx, "meshent.mesh-index-resolves");

    // Resolve: the mirror dies, the binding RE-ESTABLISHES on the
    // remapped node (the handle never moved).
    w.ResolveAndFixup_pages();
    Check(w.IsMeshEntityAlive(h), "meshent.resolve-handle-stays");
    {
        const uint32_t remapped = w.MeshEntityNode(h);
        Check(remapped != UINT32_MAX && FindMesh(w.m_hierarchy, remapped) != nullptr &&
                  FindMesh(w.m_hierarchy, remapped)->mesh == w.MeshEntityMeshIndex(h),
              "meshent.resolve-remirror");
    }

    // The KEY-DRIVEN spawn (::tour::World::SpawnMesh by row — the typed-key
    // gameplay lane: a loaded project mesh key resolves to its CURRENT
    // world row and spawns with NO authored source node).
    {
        const glm::mat4 rowFrame = glm::translate(glm::mat4(1.0f), glm::vec3(-10.0f, 0.0f, 0.0f));
        // ::tour::Material-less: no material row on the mirror.
        const MeshEntityHandle rh = w.SpawnMesh(sourceMeshIdx, rowFrame, UINT32_MAX);
        Check(bool(rh) && w.IsMeshEntityAlive(rh), "meshent.rowspawn-alive");
        const uint32_t rnode = w.MeshEntityNode(rh);
        Check(rnode != UINT32_MAX && FindMesh(w.m_hierarchy, rnode) != nullptr &&
                  FindMesh(w.m_hierarchy, rnode)->mesh == sourceMeshIdx &&
                  FindMaterial(w.m_hierarchy, rnode) == nullptr,
              "meshent.rowspawn-mirror-materialless");
        // The optional material binding: the same world material row
        // the source node carries.
        const uint32_t worldMat = FindMaterial(w.m_hierarchy, sourceNode)->material;
        const MeshEntityHandle rm = w.SpawnMesh(sourceMeshIdx, rowFrame, UINT32_MAX, worldMat);
        Check(bool(rm), "meshent.rowspawn-material-bind");
        const uint32_t mnode = w.MeshEntityNode(rm);
        Check(mnode != UINT32_MAX && FindMaterial(w.m_hierarchy, mnode) != nullptr,
              "meshent.rowspawn-material-row");
        // A bad row refuses (empty handle, never a garbage instance).
        Check(!w.SpawnMesh(UINT32_MAX, rowFrame, UINT32_MAX), "meshent.rowspawn-bad-row-refused");
        // Destroy both row spawns.
        Check(w.DestroyMesh(rh) && !w.IsMeshEntityAlive(rh), "meshent.rowspawn-destroy");
        Check(w.DestroyMesh(rm) && !w.IsMeshEntityAlive(rm), "meshent.rowspawn-destroy-2");
    }

    // The animator: a 1s translate clip on the child joint (0 -> y=2).
    tour::Clip clip;
    clip.name = "rise";
    clip.duration = 1.0;
    tour::Track track;
    track.joint = uint32_t(jointChild);
    track.channel = tour::Channel::Translate;
    track.spline = tour::Spline::Linear;
    track.keys = {tour::AnimKey{0.0, glm::vec4(0, 0, 0, 0)},
                  tour::AnimKey{1.0, glm::vec4(0, 2, 0, 0)}};
    clip.tracks.push_back(track);
    clip.cues = {{0, tour::CueKind::Sound, "rise.start"},
                 {.25, tour::CueKind::Sound, "step"},
                 {.25, tour::CueKind::Effect, "dust"},
                 {.5, tour::CueKind::Effect, "peak"},
                 {1, tour::CueKind::Sound, "rise.end"}};
    ::tour::Animator anim = w.AddAnimator(h, clip);
    Check(bool(anim) && anim.Playing(), "anim.add-ok");

    // The playback engine: Update advances + flushes the pose into the
    // TARGET cluster's scene (the first animator claims it).
    w.AdvanceAnimations(0.25f);
    {
        const auto cues = anim.TakeCues();
        Check(cues.size() == 3 && cues[0].tag == "rise.start" && cues[1].tag == "step" &&
                  cues[2].tag == "dust" && cues[2].kind == tour::CueKind::Effect &&
                  anim.TakeCues().empty(),
              "anim.cues-inclusive-start-stable-ties-drain-once");
    }
    w.AdvanceAnimations(0.25f); // two simulation ticks, no render
    Check(anim.TakeCues().size() == 1, "anim.cues-no-double-tick");
    {
        const glm::vec3 t(ap->m_hierarchy.localTransform[jointChild][3]);
        Check(std::abs(t.y - 1.0f) < 1e-4f, "anim.flush-sample");
        Check(ap->poseExternallyDriven, "anim.cluster-claimed");
        // The untracked joint keeps the REST pose.
        const glm::vec3 t0(ap->m_hierarchy.localTransform[0][3]);
        Check(std::abs(t0.y) < 1e-5f, "anim.rest-untracked");
    }
    // Multiple render timing consumes cannot advance a world or replay a
    // particle step. Shader time remains stable without a new publication.
    tour::WorldRenderTimingMailbox timing;
    tour::WorldRenderTiming frame{};
    frame.shaderTimeSeconds = 3.0;
    frame.shaderDeltaSeconds = 0.01f;
    frame.presentationDeltaSeconds = 0.02f;
    frame.particleInterpolationAlpha = 0.3f;
    timing.Set(frame);
    const auto first = timing.Consume();
    const auto second = timing.Consume();
    Check(first.particleInterpolationAlpha == 0.3f && first.shaderDeltaSeconds == 0.01f &&
              first.presentationDeltaSeconds == 0.02f,
          "timing.explicit-independent-inputs");
    Check(second.shaderTimeSeconds == 3.0 && second.particleInterpolationAlpha == 0.3f &&
              second.shaderDeltaSeconds == 0.0f && second.presentationDeltaSeconds == 0.0f,
          "timing.repeat-render-retains-interpolation");
    Check(std::abs(ap->m_hierarchy.localTransform[jointChild][3].y - 1.0f) < 1e-4f,
          "anim.render-timing-does-not-advance-pose");
    // Pause freezes; resume continues.
    anim.Pause();
    w.Update(0.25f);
    Check(anim.TakeCues().empty(), "anim.cues-pause");
    {
        const glm::vec3 t(ap->m_hierarchy.localTransform[jointChild][3]);
        Check(std::abs(t.y - 1.0f) < 1e-4f, "anim.pause-freezes");
    }
    anim.Resume();
    w.Update(0.25f);
    {
        const glm::vec3 t(ap->m_hierarchy.localTransform[jointChild][3]);
        Check(std::abs(t.y - 1.5f) < 1e-4f, "anim.resume-continues");
    }
    // Speed 2 + 0.25s: the cursor moves 0.75 -> 1.25 -> the LOOP wraps
    // once to 0.25 -> y = 0.5.
    anim.SetSpeed(2.0f);
    w.Update(0.25f);
    {
        const glm::vec3 t(ap->m_hierarchy.localTransform[jointChild][3]);
        Check(std::abs(t.y - 0.5f) < 1e-4f, "anim.speed-loop-wrap");
    }
    {
        const auto cues = anim.TakeCues();
        Check(cues.size() == 4 && cues.front().tag == "rise.end" && cues[1].tag == "rise.start" &&
                  cues.back().tag == "dust",
              "anim.cues-loop-end-before-zero");
    }
    Check(std::abs(anim.Speed() - 2.0f) < 1e-5f, "anim.speed-reads");

    // CrossFade (back to speed 1): the current (rise @ 0.25, heading
    // to y=2) fades against a sink clip (y 0 -> -2) over 1s. At the
    // fade midpoint: rise has advanced to 0.75 (y=1.5), sink sits at
    // its 0.5 point (y=-1), the 0.5/0.5 blend -> y = 0.25.
    anim.SetSpeed(1.0f);
    tour::Clip sink;
    sink.name = "sink";
    sink.duration = 1.0;
    tour::Track sinkTrack;
    sinkTrack.joint = uint32_t(jointChild);
    sinkTrack.channel = tour::Channel::Translate;
    sinkTrack.spline = tour::Spline::Linear;
    sinkTrack.keys = {tour::AnimKey{0.0, glm::vec4(0, 0, 0, 0)},
                      tour::AnimKey{1.0, glm::vec4(0, -2, 0, 0)}};
    sink.tracks.push_back(sinkTrack);
    sink.cues = {{0, tour::CueKind::Sound, "sink"}, {1, tour::CueKind::Effect, "splash"}};
    anim.CrossFade(sink, 1.0f);
    w.Update(0.5f);
    {
        const auto cues = anim.TakeCues();
        Check(cues.size() == 1 && cues[0].tag == "sink", "anim.cues-fade-incoming-only");
    }
    {
        const glm::vec3 t(ap->m_hierarchy.localTransform[jointChild][3]);
        Check(std::abs(t.y - 0.25f) < 1e-3f, "anim.crossfade-blend");
    }

    w.Update(0.5f);
    {
        const auto cues = anim.TakeCues();
        Check(cues.size() == 2 && cues[0].tag == "splash" && cues[1].tag == "sink",
              "anim.cues-fade-promotion");
    }
    anim.Play(clip, false);
    w.Update(1.25f);
    Check(anim.TakeCues().size() == clip.cues.size(), "anim.cues-one-shot");
    Check(!anim.Playing() &&
              std::abs(ap->m_hierarchy.localTransform[jointChild][3].y - 2.0f) < 1e-4f,
          "anim.one-shot-endpoint");
    anim.Play(tour::Clip{}, false);
    w.Update(0.1f);
    Check(!anim.Playing(), "anim.empty-one-shot-retires");
    anim.Play(clip, true);
    anim.SetSpeed(1e20f);
    w.Update(1.0f);
    Check(anim.TakeCues().size() == 256, "anim.cues-huge-dt-bounded");
    anim.SetSpeed(1.0f);
    w.Update(0.25f);
    Check(std::abs(ap->m_hierarchy.localTransform[jointChild][3].y - 0.5f) < 1e-4f,
          "anim.large-wrap-resumes");

    // DestroyMesh: the ATTACHED animator dies with the entity (the
    // Kill() contract) + the cluster's claim clears.
    const AnimatorHandle animHandle = anim.handle();
    Check(w.DestroyMesh(h), "meshent.destroy");
    Check(!w.IsMeshEntityAlive(h) && !w.DestroyMesh(h), "meshent.destroy-stale-invalid");
    Check(!w.IsAnimatorAlive(animHandle), "anim.dies-with-mesh");
    Check(!ap->poseExternallyDriven, "anim.claim-cleared");
    Check(FindMesh(w.m_hierarchy, w.MeshEntityNode(h)) == nullptr, "meshent.rows-dropped");
    // The stale facade no-ops (never crashes).
    anim.Pause();
    anim.SetSpeed(4.0f);

    // Dropping an externally retained page must retire the animator
    // before either the next Update or the final ReleasePage.
    const auto spawned = w.SpawnMesh(sourceMeshIdx, spawnFrame, UINT32_MAX);
    auto attached = w.AddAnimator(spawned, clip);
    const auto attachedHandle = attached.handle();
    const bool retained = w.RetainPage(*ap);
    Check(bool(attached) && retained, "anim.retained-owner");
    w.UnloadCluster(*ap);
    Check(!w.IsMeshEntityAlive(spawned) && !w.IsAnimatorAlive(attachedHandle),
          "anim.unload-retires-dependents");
    Check(retained && w.ReleasePage(*ap), "anim.release-parked-page");
    w.Update(0.1f);

    // A static cluster (no skeleton) refuses the animator.
    {
        ::tour::World w2;
        auto s = std::make_unique<tour::WorldPage>(nullptr);
        s->SetOfflineMode(true);
        addNode(s->m_hierarchy, -1, 0);
        const auto smh = s->staticMeshes.create(::tour::StaticMesh{});
        SetMesh(s->m_hierarchy, 0, smh.index());
        w2.RegisterPage(std::move(s));
        w2.ResolveAndFixup_pages();
        uint32_t src = UINT32_MAX;
        for (const ::tour::MeshRow& row : w2.m_hierarchy.tables.meshes)
            src = row.node;
        MeshEntityHandle sh = w2.SpawnMeshFromNode(src, glm::mat4(1.0f), UINT32_MAX);
        Check(bool(sh), "anim.static-spawn");
        ::tour::Animator refused = w2.AddAnimator(sh, clip);
        Check(!bool(refused), "anim.static-refused");
    }
}

// A single cooked cluster must retain source slot ids (including holes),
// metadata and association tables without rebuilding nodes through addNode.
void TestSingleClusterBulkResolve() {
    using namespace smvk;
    ::tour::World w;
    auto c = std::make_unique<::tour::WorldPage>(nullptr);
    c->SetOfflineMode(true);
    const int root = addNode(c->m_hierarchy, -1, 0);
    const int child = addNode(c->m_hierarchy, root, 1);
    const int retired = addNode(c->m_hierarchy, root, 1);
    const auto light = c->CreateLight(::tour::SceneLight{});
    SetLight(c->m_hierarchy, ::tour::NodeId(child), light.index());
    ::tour::UnlinkNodeFromParent(c->m_hierarchy, retired);
    ::tour::RetireNodeSlot(c->m_hierarchy, ::tour::NodeId(retired));
    const size_t sourceSlots = c->m_hierarchy.hierarchy.size();
    ::tour::WorldPage* ptr = c.get();
    w.RegisterPage(std::move(c));
    w.ResolveAndFixup_pages();
    // FLAT WORLD: no synthetic root — the merged scene is the source
    // scene verbatim (same slot count, parents untouched).
    Check(w.m_hierarchy.hierarchy.size() == sourceSlots, "single.bulk.slot-count");
    Check(w.pageMergedNodes.size() == 1 && w.pageMergedNodes[0].size() == sourceSlots &&
              w.pageMergedNodes[0][::tour::NodeId(root)] == ::tour::NodeId(root) &&
              w.pageMergedNodes[0][::tour::NodeId(child)] == ::tour::NodeId(child) &&
              w.pageMergedNodes[0][::tour::NodeId(retired)] == UINT32_MAX,
          "single.bulk.identity-and-holes");
    Check(w.m_hierarchy.hierarchy[::tour::NodeId(root)].parent == -1 &&
              w.m_hierarchy.hierarchy[::tour::NodeId(child)].parent == root,
          "single.bulk.parents-preserved");
    Check(w.lightLocations.size() == 1 && w.lightLocations[0].cluster == ptr &&
              FindLight(w.m_hierarchy, ::tour::NodeId(child)) != nullptr,
          "single.bulk.light-remap");
    Check(ptr->m_hierarchy.hierarchy.size() == sourceSlots &&
              ptr->m_hierarchy.hierarchy[::tour::NodeId(root)].parent == -1,
          "single.bulk.source-intact");
    w.ResolveAndFixup_pages();
    Check(w.m_hierarchy.hierarchy.size() == sourceSlots && w.lightLocations.size() == 1,
          "single.bulk.repeat-resolve");
}

void TestSceneNodeBudget() {
    using namespace smvk;
    ::tour::TransformHierarchy slots;
    slots.ReserveNodeSlots(3);
    Check(slots.hierarchy.capacity() >= 3 && slots.localTransform.capacity() >= 3 &&
              slots.localTransformDouble.capacity() >= 3 && slots.nodeGeneration.capacity() >= 3,
          "budget.reserved-before-first-node");
    const auto* initial = slots.hierarchy.data();
    addNode(slots, -1, 0, false);
    addNode(slots, -1, 0, false);
    addNode(slots, -1, 0, false);
    Check(slots.hierarchy.size() == 3 && slots.hierarchy.data() == initial,
          "budget.exact-capacity-no-realloc");

    ::tour::World w;
    w.ConfigureSceneNodeBudget(3); // 3 cluster nodes, no synthetic root slot
    auto c = std::make_unique<::tour::WorldPage>(nullptr);
    for (int i = 0; i < 3; ++i)
        addNode(c->m_hierarchy, -1, 0, false);
    w.RegisterPage(std::move(c));
    w.ResolveAndFixup_pages();
    Check(w.m_hierarchy.hierarchy.size() == 3, "budget.world-exact-capacity");
    const auto* mergedStorage = w.m_hierarchy.hierarchy.data();
    w.ResolveAndFixup_pages();
    Check(w.m_hierarchy.hierarchy.size() == 3 && w.m_hierarchy.hierarchy.data() == mergedStorage,
          "budget.resolve-reuses-node-storage");

#if defined(__unix__) || defined(__APPLE__)
    // Death test: a budget overrun is SIGABRT (never exception, fallback,
    // invisible growth, or silent clamp).
    const pid_t pid = fork();
    if (pid == 0) {
        ::tour::TransformHierarchy overflow;
        overflow.ReserveNodeSlots(1);
        addNode(overflow, -1, 0, false);
        addNode(overflow, -1, 0, false); // must abort
        _exit(0);
    }
    int status = 0;
    Check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGABRT,
          "budget.overflow-aborts");
#endif
}

// ---------------------------------------------------------------------------
// ::tour::Material runtime state + material instances (the 32-bit userdata lane,
// docs/shader_library_design.md Phase A): the base-material default, the
// per-entity instance override, the resolve/re-key survival, the drawItems
// linkage (including the entity items — the mirror loop now runs BEFORE
// the drawItems build) and the destroy fallback.
// ---------------------------------------------------------------------------

void TestMaterialInstances() {
    using namespace smvk;
    ::tour::World w;
    // One cluster with a mesh + material (the TestMeshEntities setup,
    // static — instances are a value lane, not a geometry one).
    auto a = std::make_unique<tour::WorldPage>(nullptr);
    a->SetOfflineMode(true);
    tour::WorldPage* ap = a.get();
    const int meshNode = addNode(a->m_hierarchy, -1, 0);
    const auto mh = a->staticMeshes.create(::tour::StaticMesh{});
    SetMesh(a->m_hierarchy, ::tour::NodeId(meshNode), mh.index());
    ::tour::Material matDef{};
    matDef.rebuildPipeline();
    const auto math = a->materials.create(std::move(matDef));
    SetMaterial(a->m_hierarchy, ::tour::NodeId(meshNode), math.index());
    w.RegisterPage(std::move(a));
    w.ResolveAndFixup_pages();

    uint32_t sourceNode = UINT32_MAX;
    uint32_t materialIdx = UINT32_MAX;
    for (const ::tour::MeshRow& row : w.m_hierarchy.tables.meshes) {
        sourceNode = row.node;
        const ::tour::MaterialRow* mr = FindMaterial(w.m_hierarchy, row.node);
        if (mr)
            materialIdx = mr->material;
    }
    Check(materialIdx != UINT32_MAX, "matinst.source-found");

    // Base default: set + read + resolve through a no-instance item.
    Check(w.SetMaterialUserData(materialIdx, 0x12345678u), "matinst.default-set");
    Check(!w.SetMaterialUserData(UINT32_MAX, 1u), "matinst.default-bad-index-refused");
    Check(w.MaterialUserData(materialIdx) == 0x12345678u, "matinst.default-reads");
    const auto findItem = [&](::tour::NodeId node) -> const ::tour::World::RenderItem* {
        for (const ::tour::World::RenderItem& item : w.drawItems)
            if (item.node == node)
                return &item;
        return nullptr;
    };
    {
        const ::tour::World::RenderItem* srcItem = findItem(sourceNode);
        Check(srcItem != nullptr, "matinst.source-item");
        Check(srcItem && w.ResolvedItemUserData(*srcItem) == 0x12345678u,
              "matinst.default-resolves");
    }

    // Two entities on the SAME base material: only one overrides (the
    // damage-flash example's shape).
    const MeshEntityHandle eA = w.SpawnMeshFromNode(
        sourceNode, glm::translate(glm::mat4(1.0f), glm::vec3(10, 0, 0)), UINT32_MAX);
    const MeshEntityHandle eB = w.SpawnMeshFromNode(
        sourceNode, glm::translate(glm::mat4(1.0f), glm::vec3(20, 0, 0)), UINT32_MAX);
    Check(bool(eA) && bool(eB), "matinst.entities-spawned");
    // The mirror-loop reorder pin: after ONE resolve the entity items
    // ARE in drawItems (the old tail-position loop left them out until
    // a second resolve — they never reached forEachRenderItem).
    w.ResolveAndFixup_pages();
    {
        const ::tour::NodeId nodeA = w.MeshEntityNode(eA);
        const ::tour::NodeId nodeB = w.MeshEntityNode(eB);
        Check(nodeA != UINT32_MAX && nodeB != UINT32_MAX, "matinst.mirror-remap");
        Check(findItem(nodeA) != nullptr && findItem(nodeB) != nullptr,
              "matinst.entity-items-in-drawitems");
    }

    // Instances: create over the base, bind to entity A only.
    Check(!w.CreateMaterialInstance(UINT32_MAX), "matinst.bad-base-refused");
    const MaterialInstanceHandle inst = w.CreateMaterialInstance(materialIdx);
    Check(bool(inst) && w.IsMaterialInstanceAlive(inst), "matinst.create");
    Check(w.SetMeshMaterialInstance(eA, inst), "matinst.bind");
    Check(!w.SetMeshMaterialInstance(MeshEntityHandle{}, inst), "matinst.bind-dead-entity-refused");
    // The linkage lands at the NEXT resolve (binding marks the world,
    // the drawItems build joins the entity's mirror node).
    w.ResolveAndFixup_pages();
    w.SetMaterialInstanceUserData(inst, 0x000000FFu);
    {
        const ::tour::World::RenderItem* itemA = findItem(w.MeshEntityNode(eA));
        const ::tour::World::RenderItem* itemB = findItem(w.MeshEntityNode(eB));
        // A: the override. B: the base default. Value updates are LIVE
        // pool writes — no resolve between the set and this read.
        Check(itemA && w.ResolvedItemUserData(*itemA) == 0x000000FFu, "matinst.override-resolves");
        Check(itemB && w.ResolvedItemUserData(*itemB) == 0x12345678u,
              "matinst.sibling-inherits-default");
    }
    // Clear the override: back to the base default.
    Check(w.ClearMaterialInstanceUserDataOverride(inst), "matinst.clear-override");
    {
        const ::tour::World::RenderItem* itemA = findItem(w.MeshEntityNode(eA));
        Check(itemA && w.ResolvedItemUserData(*itemA) == 0x12345678u, "matinst.cleared-inherits");
    }
    // Destroy the instance: the entity falls back to the base default
    // (the stale linkage fails the generation check — never a stranger's
    // value), and stale handles refuse further writes.
    Check(w.DestroyMaterialInstance(inst), "matinst.destroy");
    Check(!w.IsMaterialInstanceAlive(inst), "matinst.destroy-invalidates");
    Check(!w.SetMaterialInstanceUserData(inst, 1u), "matinst.stale-set-refused");
    {
        const ::tour::World::RenderItem* itemA = findItem(w.MeshEntityNode(eA));
        Check(itemA && w.ResolvedItemUserData(*itemA) == 0x12345678u, "matinst.destroy-falls-back");
    }
    // Slot reuse: a NEW instance over the same slot keeps the OLD
    // linkage dead (generation bump) — resolving through the stale
    // drawItems linkage still reads the base default.
    const MaterialInstanceHandle inst2 = w.CreateMaterialInstance(materialIdx);
    Check(bool(inst2) && inst2 != inst, "matinst.slot-reuse");
    w.SetMaterialInstanceUserData(inst2, 0xDEADBEEFu);
    {
        const ::tour::World::RenderItem* itemA = findItem(w.MeshEntityNode(eA));
        Check(itemA && w.ResolvedItemUserData(*itemA) == 0x12345678u,
              "matinst.reuse-stale-link-dead");
    }
    // And the base default SURVIVES resolves (the re-key capture): the
    // values are keyed by the stable (owner, handle) pair.
    w.ResolveAndFixup_pages();
    Check(w.MaterialUserData(materialIdx) == 0x12345678u, "matinst.default-survives-resolve");
    {
        const ::tour::World::RenderItem* itemB = findItem(w.MeshEntityNode(eB));
        Check(itemB && w.ResolvedItemUserData(*itemB) == 0x12345678u,
              "matinst.default-resolves-after-rekey");
    }
    // Unbinding: an empty instance handle clears the override lane.
    Check(w.SetMeshMaterialInstance(eA, MaterialInstanceHandle{}), "matinst.unbind");
    Check(w.SetMeshMaterialInstance(eA, inst2) && w.DestroyMesh(eA), "matinst.retire-bound");
    const auto reused = w.SpawnMeshFromNode(sourceNode, glm::mat4(1.0f), UINT32_MAX);
    w.ResolveAndFixup_pages();
    const auto* fresh = findItem(w.MeshEntityNode(reused));
    Check(reused && reused.Index() == eA.Index() && fresh && !fresh->materialInstance,
          "matinst.recycled-entity-inherits-no-override");

    // Both material pools assign the same first handle. Resolving a
    // foreign material must keep the owner even across a full rebuild.
    auto other = std::make_unique<tour::WorldPage>(nullptr);
    other->SetOfflineMode(true);
    auto* materialPage = other.get();
    ::tour::Material second{};
    second.rebuildPipeline();
    const auto secondHandle = other->materials.create(std::move(second));
    const int secondNode = addNode(other->m_hierarchy, -1, 0);
    SetMaterial(other->m_hierarchy, tour::NodeId(secondNode), secondHandle.index());
    Check(secondHandle == math, "matinst.page-local-handle-collision");
    w.RegisterPage(std::move(other));
    w.ResolveAndFixup_pages();
    uint32_t otherIdx = UINT32_MAX;
    for (uint32_t i = 0; i < w.materialLocations.size(); ++i)
        if (w.materialLocations[i].cluster == materialPage)
            otherIdx = i;
    Check(otherIdx != UINT32_MAX, "matinst.foreign-material-found");
    const auto cross =
        w.SpawnMesh(w.MeshEntityMeshIndex(reused), glm::mat4(1.0f), UINT32_MAX, otherIdx);
    w.ResolveAndFixup_pages();
    const auto* row = cross ? FindMaterial(w.m_hierarchy, w.MeshEntityNode(cross)) : nullptr;
    Check(row && row->material == otherIdx, "matinst.foreign-owner-survives-resolve");
    auto detached = w.UnregisterPage(*materialPage);
    Check(detached && w.IsMeshEntityAlive(cross) &&
              !FindMaterial(w.m_hierarchy, w.MeshEntityNode(cross)),
          "matinst.foreign-detach-preserves-mesh");
    w.UnloadCluster(*ap);
    Check(!w.IsMaterialInstanceAlive(inst2), "matinst.unload-base-owner");
}

// ---------------------------------------------------------------------------
// The shader-family lane (docs/shader_library_design.md Phase B): the
// per-base-material ProjectLit opt-in — set/read/refusal, the re-key
// survival through resolves (the same (owner, handle) capture as the
// userdata lane), instances staying a VALUE-only lane over a family
// material, and FarShadingAt (ProjectLit materials stay FULL-LIT at the
// farthest cooked LOD — no quality specialization — so the hooks never
// silently vanish at distance; vertex-lit whole-program substitution is
// killed engine-wide, so the farthest level never demotes).
// ---------------------------------------------------------------------------

void TestMaterialShaderFamily() {
    using namespace smvk;
    ::tour::World w;
    // One cluster, one material (allowFarVertexLit ON so the far gate is
    // observable), and a TWO-LEVEL LOD chain (LOD0 + a /lod1 sibling
    // with a LOD marker) so FarShadingAt has a farthest level to read.
    auto a = std::make_unique<tour::WorldPage>(nullptr);
    a->SetOfflineMode(true);
    const int meshNode = addNode(a->m_hierarchy, -1, 0);
    const auto mh = a->staticMeshes.create(::tour::StaticMesh{});
    a->RegisterMeshUri("assets://rock", mh);
    SetMesh(a->m_hierarchy, ::tour::NodeId(meshNode), mh.index());
    ::tour::Material matDef{};
    matDef.shaderLod.allowFarVertexLit = true;
    matDef.rebuildPipeline();
    const auto math = a->materials.create(std::move(matDef));
    SetMaterial(a->m_hierarchy, ::tour::NodeId(meshNode), math.index());
    const auto mh1 = a->staticMeshes.create(::tour::StaticMesh{});
    a->RegisterMeshUri("assets://rock/lod1", mh1);
    LodInfo lod1{};
    lod1.lodIndex = 1;
    lod1.candidateCount = 2;
    lod1.simplifyError = 0.5f;
    a->RegisterMeshLod("assets://rock/lod1", lod1);
    w.RegisterPage(std::move(a));
    w.ResolveAndFixup_pages();

    uint32_t materialIdx = UINT32_MAX;
    for (const ::tour::MeshRow& row : w.m_hierarchy.tables.meshes) {
        const ::tour::MaterialRow* mr = FindMaterial(w.m_hierarchy, row.node);
        if (mr)
            materialIdx = mr->material;
    }
    Check(materialIdx != UINT32_MAX, "family.source-found");

    // Default family: StandardLit everywhere (never-set + bad index).
    Check(w.ShaderFamilyOf(materialIdx) == ::tour::MaterialShaderFamily::StandardLit,
          "family.default-standard");
    Check(w.ShaderFamilyOf(UINT32_MAX) == ::tour::MaterialShaderFamily::StandardLit,
          "family.bad-index-reads-standard");
    // Set + read + refusal.
    Check(w.SetMaterialShaderFamily(materialIdx, ::tour::MaterialShaderFamily::ProjectLit),
          "family.set");
    Check(!w.SetMaterialShaderFamily(UINT32_MAX, ::tour::MaterialShaderFamily::ProjectLit),
          "family.bad-index-refused");
    Check(w.ShaderFamilyOf(materialIdx) == ::tour::MaterialShaderFamily::ProjectLit,
          "family.reads");
    // The re-key capture: the family assignment survives resolves (the
    // stable (owner, handle) pair re-emits into the new index layout).
    w.ResolveAndFixup_pages();
    Check(w.ShaderFamilyOf(materialIdx) == ::tour::MaterialShaderFamily::ProjectLit,
          "family.survives-resolve");
    // Instances over a family material are the VALUE lane only — the
    // family inherits from the base, nothing per-instance exists.
    const MaterialInstanceHandle inst = w.CreateMaterialInstance(materialIdx);
    Check(bool(inst) && w.IsMaterialInstanceAlive(inst), "family.instance-over-family-material");
    Check(w.SetMaterialInstanceUserData(inst, 0x0000FF00u), "family.instance-override-still-works");
    // FarShadingAt: ProjectLit materials stay FULL-LIT at the farthest
    // level (default{} — no vertex-lit substitution, no quality spec);
    // vertex-lit substitution is killed engine-wide, so the same material
    // with the family off also stays lit (no demotion).
    const uint32_t meshIdx = 0; // the single registered LOD0 mesh
    Check(w.FarShadingAt(meshIdx, 1, materialIdx).vertexLit == false, "family.far-stays-lit");
    Check(w.FarShadingAt(meshIdx, 1, materialIdx).isDefault(), "family.far-no-spec");
    Check(w.FarShadingAt(meshIdx, 0, materialIdx).vertexLit == false, "family.near-stays-lit");
    w.SetMaterialShaderFamily(materialIdx, ::tour::MaterialShaderFamily::StandardLit);
    Check(w.FarShadingAt(meshIdx, 1, materialIdx).vertexLit == false,
          "family.standard-far-stays-lit");
}

void TestDecalEntities() {
    tour::World w;

    // One pak cluster carrying a COOKED decal (node + pool def in the
    // cluster's own scene — the resolve-foldable route).
    auto a = std::make_unique<tour::WorldPage>(nullptr);
    tour::WorldPage* ap = a.get();
    {
        ::tour::SceneDecal def{};
        def.albedoUri = "decals/blood_albedo";
        def.normalUri = "decals/blood_normal";
        def.opacity = 0.9f;
        def.seed = 11u;
        def.name = "cooked_splat";
        const auto h = a->CreateDecal(std::move(def));
        const int node = addNode(a->m_hierarchy, -1, 0);
        SetDecal(a->m_hierarchy, uint32_t(node), h.index());
    }
    w.RegisterPage(std::move(a));
    w.ResolveAndFixup_pages();
    Check(w.decalLocations.size() == 1, "decal.resolve.count");
    Check(w.decalLocations[0].cluster == ap && w.decalLocations[0].handle.valid(),
          "decal.resolve.location");

    // ::tour::config::Runtime creation (the app-preset / J-spawn route): node + def land
    // in the DYNAMIC cluster, linked incrementally (no resolve).
    const glm::mat4 frame = ::tour::DecalNodeFrame(glm::vec3(1.0f, 0.5f, 2.0f),
                                                   glm::vec3(0, -1, 0),
                                                   glm::vec3(0, 1, 0),
                                                   glm::vec3(0.5f, 0.5f, 0.75f));
    ::tour::SceneDecal rt{};
    rt.albedoUri = "decals/blood_albedo";
    rt.seed = 23u;
    rt.name = "runtime_splat";
    const ::tour::NodeId node = w.CreateDecalAt(frame, std::move(rt));
    Check(node != UINT32_MAX, "decal.create.node");
    Check(w.decalLocations.size() == 2, "decal.create.count");
    const ::tour::DecalRow* drow = FindDecal(w.m_hierarchy, node);
    Check(drow != nullptr, "decal.create.link");
    Check(drow != nullptr && w.decalLocations[drow->decal].cluster != nullptr &&
              w.decalLocations[drow->decal].cluster->isDynamic,
          "decal.create.dynamic");
    // The frame IS the node transform (CreateDecalAt contract).
    Check(w.m_hierarchy.localTransform[node] == frame, "decal.create.frame");

    // Shape round-trip from the node transform: center from the
    // translation, half extents from the column lengths.
    const glm::mat4& g = w.m_hierarchy.globalTransform[node];
    Check(glm::length(glm::vec3(g[3]) - glm::vec3(1.0f, 0.5f, 2.0f)) < 1e-5f, "decal.frame.center");
    Check(std::abs(glm::length(glm::vec3(g[0])) - 0.5f) < 1e-5f &&
              std::abs(glm::length(glm::vec3(g[1])) - 0.5f) < 1e-5f &&
              std::abs(glm::length(glm::vec3(g[2])) - 0.75f) < 1e-5f,
          "decal.frame.half");

    // Unload the pak cluster: its COOKED decal vanishes, while the
    // runtime entity FOLDS BACK IN from the dynamic cluster's own scene
    // (its durable home — see CreateDecalAt) with a fresh world node id
    // and a rebuilt link.
    w.UnloadCluster(*ap);
    Check(w.decalLocations.size() == 1, "decal.unload.count");
    Check(w.decalLocations[0].cluster->isDynamic, "decal.unload.survivor");
    bool foldedLink = false;
    for (const ::tour::DecalRow& row : w.m_hierarchy.tables.decals)
        foldedLink = foldedLink || row.decal < w.decalLocations.size();
    Check(foldedLink, "decal.unload.folded.link");
    // The folded node carries the same placement frame (cluster-scene
    // original, not the merged-scene mirror).
    for (const ::tour::DecalRow& row : w.m_hierarchy.tables.decals) {
        const glm::mat4& fg = w.m_hierarchy.globalTransform[row.node];
        Check(glm::length(glm::vec3(fg[3]) - glm::vec3(1.0f, 0.5f, 2.0f)) < 1e-5f,
              "decal.unload.folded.frame");
        break;
    }
}

// Bake-payload channel contract (the GI/cubemap content home): dynamic
// cluster first (runtime quick-bakes override pak payloads), then pak
// clusters in registration order; cluster unload drops its payloads.
void TestBakePayloadChannel() {
    tour::World w;
    auto a = std::make_unique<tour::WorldPage>(nullptr);
    tour::WorldPage* ap = a.get();
    a->AddBakePayload("gi/scene.sggi", {1, 2, 3, 4});
    a->AddBakePayload("gi/scene_0.sgrv", {5});
    w.RegisterPage(std::move(a));

    // Pak payload resolves.
    auto s = w.ReadBakeBytes("gi/scene_0.sgrv");
    Check(s.size() == 1 && s[0] == 5, "bake.pak.read");

    // ::tour::config::Runtime injection on the DYNAMIC cluster overrides the pak payload
    // at the same path and adds new ones.
    tour::WorldPage& dyn = w.EnsureDynamicPage(nullptr);
    dyn.AddBakePayload("gi/scene.sggi", {9, 9});
    dyn.AddBakePayload("gi/quick.sgrv", {7});
    auto over = w.ReadBakeBytes("gi/scene.sggi");
    Check(over.size() == 2 && over[0] == 9, "bake.dynamic.override");
    auto add = w.ReadBakeBytes("gi/quick.sgrv");
    Check(add.size() == 1 && add[0] == 7, "bake.inject");
    Check(w.ReadBakeBytes("gi/missing").empty(), "bake.miss");

    // Unloading the pak cluster drops its payloads; the dynamic
    // injections survive.
    w.UnloadCluster(*ap);
    auto kept = w.ReadBakeBytes("gi/scene.sggi");
    Check(kept.size() == 2 && kept[0] == 9, "bake.unload.dyn.survives");
    Check(w.ReadBakeBytes("gi/scene_0.sgrv").empty(), "bake.unload.pak.dropped");
}

// Env-zone entities (see ::tour::ZoneCovers/::tour::ZoneAtPosition): coverage from the
// node transform (scale = half extents, INFINITE components = unbounded
// slabs), resolution by priority descending then innermost, zoneForNode
// resolving a node's world origin.
void TestEnvZones() {
    ::tour::TransformHierarchy scene;
    // Zone A: a big box at the origin, half extents (10, 10, 10).
    ::tour::NodeId zoneA = UINT32_MAX;
    {
        const int n = addNode(scene, -1, 0);
        glm::mat4 m(1.0f);
        m[0] = glm::vec4(10.0f, 0.0f, 0.0f, 0.0f);
        m[1] = glm::vec4(0.0f, 10.0f, 0.0f, 0.0f);
        m[2] = glm::vec4(0.0f, 0.0f, 10.0f, 0.0f);
        scene.localTransform[size_t(n)] = m;
        tour::SceneEnv envA{};
        SetEnv(scene, uint32_t(n), envA);
        zoneA = uint32_t(n);
        ::tour::markAsChanged(scene, n);
    }
    ::tour::recalculateGlobalTransforms(scene);
    Check(::tour::ZoneCovers(scene, zoneA, glm::vec3(5.0f, 5.0f, 5.0f)), "zone.cover.inside");
    Check(!::tour::ZoneCovers(scene, zoneA, glm::vec3(10.5f, 0.0f, 0.0f)), "zone.cover.outside");

    // Zone B: a SMALL box at the origin, inside A (same priority ->
    // innermost wins at the shared region; C never covers it).
    ::tour::NodeId zoneB = UINT32_MAX;
    {
        const int n = addNode(scene, -1, 0);
        glm::mat4 m(1.0f);
        m[0] = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
        m[1] = glm::vec4(0.0f, 1.0f, 0.0f, 0.0f);
        m[2] = glm::vec4(0.0f, 0.0f, 1.0f, 0.0f);
        m[3] = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        scene.localTransform[size_t(n)] = m;
        tour::SceneEnv envB{};
        SetEnv(scene, uint32_t(n), envB);
        zoneB = uint32_t(n);
        ::tour::markAsChanged(scene, n);
    }
    ::tour::recalculateGlobalTransforms(scene);

    // Zone C: overlaps A but NOT B (center (5,0,0), half 2), PRIORITY 5
    // -> wins wherever it covers.
    ::tour::NodeId zoneC = UINT32_MAX;
    {
        const int n = addNode(scene, -1, 0);
        glm::mat4 m(1.0f);
        m[0] = glm::vec4(2.0f, 0.0f, 0.0f, 0.0f);
        m[1] = glm::vec4(0.0f, 2.0f, 0.0f, 0.0f);
        m[2] = glm::vec4(0.0f, 0.0f, 2.0f, 0.0f);
        m[3] = glm::vec4(5.0f, 0.0f, 0.0f, 1.0f);
        scene.localTransform[size_t(n)] = m;
        tour::SceneEnv envC{};
        envC.zonePriority = 5.0f;
        SetEnv(scene, uint32_t(n), envC);
        zoneC = uint32_t(n);
        ::tour::markAsChanged(scene, n);
    }
    ::tour::recalculateGlobalTransforms(scene);

    Check(::tour::ZoneAtPosition(scene, glm::vec3(0.5f)) == zoneB, "zone.resolve.innermost");
    Check(::tour::ZoneAtPosition(scene, glm::vec3(5.0f, 0.0f, 0.0f)) == zoneC,
          "zone.resolve.priority");
    Check(::tour::ZoneAtPosition(scene, glm::vec3(9.0f, 0.0f, 0.0f)) == zoneA,
          "zone.resolve.outer");
    Check(::tour::ZoneAtPosition(scene, glm::vec3(50.0f)) == UINT32_MAX, "zone.resolve.none");

    // Zone D: an INFINITE slab (unbounded X, bounded Y/Z) — covers any X
    // inside its Y/Z band; loses ties against bounded zones.
    ::tour::NodeId zoneD = UINT32_MAX;
    {
        const int n = addNode(scene, -1, 0);
        glm::mat4 m(1.0f);
        const float inf = std::numeric_limits<float>::infinity();
        m[0] = glm::vec4(inf, 0.0f, 0.0f, 0.0f);
        m[1] = glm::vec4(0.0f, 2.0f, 0.0f, 0.0f);
        m[2] = glm::vec4(0.0f, 0.0f, 2.0f, 0.0f);
        m[3] = glm::vec4(0.0f, 5.0f, 0.0f, 1.0f);
        scene.localTransform[size_t(n)] = m;
        tour::SceneEnv envD{};
        SetEnv(scene, uint32_t(n), envD);
        zoneD = uint32_t(n);
        ::tour::markAsChanged(scene, n);
    }
    ::tour::recalculateGlobalTransforms(scene);
    Check(::tour::ZoneCovers(scene, zoneD, glm::vec3(1e6f, 5.0f, 0.0f)), "zone.infinity.cover");
    Check(!::tour::ZoneCovers(scene, zoneD, glm::vec3(0.0f, 33.0f, 0.0f)),
          "zone.infinity.boundedY");
    // Inside D's band AND inside A (both priority 0): A is bounded
    // (volume 1000) vs D unbounded -> A wins the tie (innermost).
    Check(::tour::ZoneAtPosition(scene, glm::vec3(1.0f, 5.0f, 0.0f)) != zoneD,
          "zone.infinity.loses.ties");

    // zoneForNode: a node's world origin resolves its zone.
    {
        const int n = addNode(scene, -1, 0);
        glm::mat4 m(1.0f);
        m[3] = glm::vec4(0.5f, 0.5f, 0.5f, 1.0f); // inside zone B
        scene.localTransform[size_t(n)] = m;
        ::tour::markAsChanged(scene, n);
        ::tour::recalculateGlobalTransforms(scene);
        Check(::tour::ZoneAtPosition(scene, glm::vec3(scene.globalTransform[size_t(n)][3])) ==
                  zoneB,
              "zone.fornode.origin");
    }
    // ::tour::World-level wrapper (the merged-scene API the hosts use).
    {
        tour::World w;
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        c->m_hierarchy = scene;
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.tables.envs.size() == 4, "zone.world.merged");
        const ::tour::NodeId worldB = w.zoneAtPosition(glm::vec3(2.5f, 0.5f, 0.5f));
        Check(worldB != UINT32_MAX && FindEnv(w.m_hierarchy, worldB) != nullptr,
              "zone.world.resolve");
    }
}

void TestActiveEnvironmentFirstWins() {
    // ::tour::WorldPage carrying env blocks: root + numbered env nodes, one
    // elevation per block (exact floats — resolve copies verbatim).
    auto addEnvBlock = [](tour::WorldPage& cl, int parent, float sunEl) {
        const int n = addNode(cl.m_hierarchy, parent, 0);
        tour::SceneEnv e{};
        e.sunElevation = sunEl;
        SetEnv(cl.m_hierarchy, uint32_t(n), e);
        return n;
    };
    // First scene loaded wins: A selects el 20, B selects el 30.
    // A's stored look is deliberately stale (el 99) so only the pick —
    // not the first-wins value copy — can produce el 20.
    {
        tour::World w;
        auto a = std::make_unique<tour::WorldPage>(nullptr);
        const int aRoot = addNode(a->m_hierarchy, -1, 0);
        addEnvBlock(*a, aRoot, 10.0f);
        const int aSel = addEnvBlock(*a, aRoot, 20.0f);
        a->m_hierarchy.activeEnvironment = uint32_t(aSel);
        a->m_hierarchy.environment.sunElevation = 99.0f;
        a->m_hierarchy.envAuthored = true;
        w.RegisterPage(std::move(a));
        auto b = std::make_unique<tour::WorldPage>(nullptr);
        const int bRoot = addNode(b->m_hierarchy, -1, 0);
        const int bSel = addEnvBlock(*b, bRoot, 30.0f);
        b->m_hierarchy.activeEnvironment = uint32_t(bSel);
        b->m_hierarchy.envAuthored = true;
        w.RegisterPage(std::move(b));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.activeEnvironment != UINT32_MAX, "actenv.kept");
        const ::tour::EnvRow* it = FindEnv(w.m_hierarchy, w.m_hierarchy.activeEnvironment);
        Check(it != nullptr, "actenv.in-table");
        Check(it != nullptr && it->environment.sunElevation == 20.0f, "actenv.first-wins");
        Check(w.m_hierarchy.environment.sunElevation == 20.0f, "actenv.resolved-over-stale");
        Check(w.m_hierarchy.envAuthored, "actenv.authored");
    }
    // An unselected first scene defers: A selects nothing, B's pick wins.
    {
        tour::World w;
        auto a = std::make_unique<tour::WorldPage>(nullptr);
        const int aRoot = addNode(a->m_hierarchy, -1, 0);
        addEnvBlock(*a, aRoot, 10.0f);
        a->m_hierarchy.activeEnvironment = UINT32_MAX;
        w.RegisterPage(std::move(a));
        auto b = std::make_unique<tour::WorldPage>(nullptr);
        const int bRoot = addNode(b->m_hierarchy, -1, 0);
        const int bSel = addEnvBlock(*b, bRoot, 30.0f);
        b->m_hierarchy.activeEnvironment = uint32_t(bSel);
        w.RegisterPage(std::move(b));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.activeEnvironment != UINT32_MAX, "actenv.defer-kept");
        Check(w.m_hierarchy.environment.sunElevation == 30.0f, "actenv.defer-resolved");
    }
    // Dangling selection (valid node, no block) clears to none and the
    // look falls back to the default block.
    {
        tour::World w;
        auto a = std::make_unique<tour::WorldPage>(nullptr);
        const int aRoot = addNode(a->m_hierarchy, -1, 0);
        addEnvBlock(*a, aRoot, 10.0f);
        const int aDangle = addNode(a->m_hierarchy, aRoot, 0);
        a->m_hierarchy.activeEnvironment = uint32_t(aDangle);
        a->m_hierarchy.envAuthored = true;
        w.RegisterPage(std::move(a));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.activeEnvironment == UINT32_MAX, "actenv.dangling-cleared");
        Check(w.m_hierarchy.environment.sunElevation == 55.0f, "actenv.dangling-fallback");
    }
}

// Epoch 6: the resolve carries the previously cluster-scene-only
// tables (giVolume/cubemap/export) + metadata uuids into the world
// scene, with overlapping cluster-local node numbers remapped apart.
void TestResolveCarriesInlineTables() {
    tour::World w;
    auto c1 = std::make_unique<tour::WorldPage>(nullptr);
    c1->SetOfflineMode(true);
    auto c2 = std::make_unique<tour::WorldPage>(nullptr);
    c2->SetOfflineMode(true);
    // OVERLAPPING local ids: node 1 in both clusters.
    for (tour::WorldPage* c : {c1.get(), c2.get()}) {
        addNode(c->m_hierarchy, -1, 0);
        addNode(c->m_hierarchy, 0, 1);
    }
    ::tour::SceneGiVolume gv{};
    gv.priority = 7;
    SetGiVolume(c1->m_hierarchy, 1, gv);
    ::tour::SceneCubemap cb{};
    cb.radius = 9.5f;
    SetCubemap(c2->m_hierarchy, 1, cb);
    ::tour::SceneExportSettings es{};
    es.lodError = 0.25f;
    c2->m_hierarchy.tables.exports.push_back({"ExportSettings", es});
    SetNodeUuidRaw(c1->m_hierarchy, 1, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    ::tour::setNodeName(c1->m_hierarchy, 1, "GIV_a");
    w.RegisterPage(std::move(c1));
    w.RegisterPage(std::move(c2));
    w.ResolveAndFixup_pages();
    const ::tour::TransformHierarchy& s = w.m_hierarchy;
    size_t gi = 0, cbm = 0, ex = 0;
    for (const ::tour::GiVolumeRow& r : s.tables.giVolumes) {
        ++gi;
        Check(r.volume.priority == 7, "resolve.givolume-carried");
    }
    for (const CubemapRow& r : s.tables.cubemaps) {
        ++cbm;
        Check(r.cubemap.radius == 9.5f, "resolve.cubemap-carried");
    }
    for (const ::tour::ExportRow& r : s.tables.exports) {
        ++ex;
        Check(r.settings.lodError == 0.25f, "resolve.export-carried");
    }
    Check(gi == 1 && cbm == 1 && ex == 1, "resolve.inline-table-counts");
    // Metadata never OVER-allocates past the slot count (the pre-6b
    // resolve's base-offset append double-allocated a phantom second
    // region — 7 entries for 5 nodes). It may legitimately LAG the
    // node count: the lazy contract (addNode doesn't grow it;
    // entries beyond read as unnamed).
    Check(s.metadata.size() <= s.hierarchy.size(), "resolve.metadata-bounded");
    // Overlap remapped apart: both rows live at distinct world nodes.
    const ::tour::GiVolumeRow* g1 = nullptr;
    for (const ::tour::GiVolumeRow& r : s.tables.giVolumes)
        if (r.volume.priority == 7)
            g1 = &r;
    const CubemapRow* k2 = nullptr;
    for (const CubemapRow& r : s.tables.cubemaps)
        if (r.cubemap.radius == 9.5f)
            k2 = &r;
    Check(g1 != nullptr, "resolve.givolume-row-found");
    Check(k2 != nullptr, "resolve.cubemap-row-found");
    // Identity AT THE ROW'S OWN NODE (the whole-array uuid search this
    // test used before masked a real indexing bug: the pre-6b resolve
    // wrote names/uuids past the appended nodes, so the uuid existed
    // SOMEWHERE and the weak check passed while ::tour::getNodeName/GetNodeUuid
    // answered empty at the actual node). Name AND uuid must land on
    // the exact node that carries the row.
    if (g1 && k2) {
        Check(g1->node != k2->node, "resolve.overlap-remapped-apart");
        Check(GetNodeUuid(s, g1->node) == "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
              "resolve.uuid-at-row-node");
        Check(::tour::getNodeName(s, int(g1->node)) == "GIV_a", "resolve.name-at-row-node");
    }
    // Rebuild the derived index from scratch: identical answers.
    RebuildNodeRows(w.m_hierarchy);
    if (g1)
        Check(FindGiVolume(w.m_hierarchy, g1->node) != nullptr, "resolve.rebuild-stale-free");
}

// PROJECT-DEFINED SCHEMA ASSOCIATIONS (Engine/Scene/node_schema.h):
// the world fold carries each cluster's typed rows into the merged
// table — nodes remapped, cooked value bytes VERBATIM (no decode at
// fold time; the generated project::types own the decode), and the
// row's node transform readable from the merged scene (the
// instance-qualified identity gameplay iterates).
void TestSchemaAssocFold() {
    tour::World w;
    auto c1 = std::make_unique<tour::WorldPage>(nullptr);
    c1->SetOfflineMode(true);
    auto c2 = std::make_unique<tour::WorldPage>(nullptr);
    c2->SetOfflineMode(true);
    // OVERLAPPING local ids: node 1 in both clusters, each carrying a
    // schema association with DISTINCT cooked bytes.
    for (tour::WorldPage* c : {c1.get(), c2.get()}) {
        addNode(c->m_hierarchy, -1, 0);
        addNode(c->m_hierarchy, 0, 1);
    }
    const std::vector<uint8_t> valsA = {0x11, 0x22, 0x33, 0x44};
    const std::vector<uint8_t> valsB = {0xAA, 0xBB};
    Check(SetSchemaAssoc(c1->m_hierarchy, 1, 3001, valsA), "schemafold.set-a");
    Check(SetSchemaAssoc(c2->m_hierarchy, 1, 3002, valsB), "schemafold.set-b");
    ::tour::setNodeName(c1->m_hierarchy, 1, "SpawnerA");
    ::tour::setNodeName(c2->m_hierarchy, 1, "SpawnerB");
    w.RegisterPage(std::move(c1));
    w.RegisterPage(std::move(c2));
    w.ResolveAndFixup_pages();
    const ::tour::TransformHierarchy& s = w.m_hierarchy;
    Check(s.tables.schemaAssocs.size() == 2, "schemafold.both-carried");
    const ::tour::SchemaAssocRow* a = nullptr;
    const ::tour::SchemaAssocRow* b = nullptr;
    for (const ::tour::SchemaAssocRow& r : s.tables.schemaAssocs) {
        if (r.schemaId == 3001)
            a = &r;
        if (r.schemaId == 3002)
            b = &r;
    }
    Check(a != nullptr && b != nullptr, "schemafold.rows-found");
    if (a && b) {
        // Verbatim bytes, distinct world nodes (the overlap remapped
        // apart), and the row's node TRANSFORM + name readable from
        // the merged scene — the instance-qualified read lane.
        Check(a->values == valsA && b->values == valsB, "schemafold.values-verbatim");
        Check(a->node != b->node, "schemafold.nodes-remapped-apart");
        Check(a->node < s.hierarchy.size() && b->node < s.hierarchy.size(),
              "schemafold.nodes-in-range");
        Check(::tour::getNodeName(s, int(a->node)) == "SpawnerA" &&
                  ::tour::getNodeName(s, int(b->node)) == "SpawnerB",
              "schemafold.identity-at-row-node");
        Check(s.globalTransform.size() > a->node, "schemafold.transform-readable");
        // The derived index resolves both.
        Check(FindSchemaAssoc(w.m_hierarchy, a->node) == a &&
                  FindSchemaAssoc(w.m_hierarchy, b->node) == b,
              "schemafold.find-resolves");
    }
    // Unload ONE cluster: only its rows fold away — the other
    // instance's association survives untouched (the additive-scene
    // contract).
    if (w.pages.size() == 2) {
        w.UnloadCluster(*w.pages[0]);
        Check(w.m_hierarchy.tables.schemaAssocs.size() == 1 &&
                  w.m_hierarchy.tables.schemaAssocs[0].schemaId == 3002,
              "schemafold.remove-one-keeps-other");
    }
}

// Epoch 6b: the resolve's SLOT-ASSOCIATION map — a cluster scene with
// a retired slot (a hole) resolves correctly: live nodes land with
// intact links, the hole never enters the world scene, and node-id
// refs (defaultCameraNode) ride the map instead of +offset arithmetic.
void TestResolveHoledCluster() {
    tour::World w;
    auto c = std::make_unique<tour::WorldPage>(nullptr);
    c->SetOfflineMode(true);
    ::tour::TransformHierarchy& cs = c->m_hierarchy;
    const int root = addNode(cs, -1, 0);
    const int a = addNode(cs, root, 1);
    const int b = addNode(cs, root, 1);
    SetNodeUuidRaw(cs, uint32_t(b), "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    // The cook-time static-merge shape: retire a MIDDLE subtree.
    ::tour::deleteSceneNodes(cs, {(uint32_t)a});
    Check(::tour::LiveNodeCount(cs) == 2 && cs.hierarchy.size() == 3, "holedresolve.cluster-hole");
    cs.defaultCameraNode = uint32_t(b);
    w.RegisterPage(std::move(c));
    w.ResolveAndFixup_pages();
    const ::tour::TransformHierarchy& s = w.m_hierarchy;
    // The single-content-cluster identity copy (#228): source slots stay
    // 1:1 - the world scene carries the cluster's slots INCLUDING the
    // retired hole (kept retired, never recycled). FLAT WORLD: no
    // synthetic root, so the scene IS the cluster's slot layout.
    // Slot map: 0 = cluster root, 1 = the hole, 2 = b.
    Check(s.hierarchy.size() == 3 && ::tour::LiveNodeCount(s) == 2, "holedresolve.world-dense");
    // The cluster root keeps its source id (0) and STAYS a root (no
    // synthetic reparenting).
    Check(s.hierarchy[0].parent == -1 && s.hierarchy[0].firstChild == 2,
          "holedresolve.cluster-root-stays-root");
    // b (source slot 2) links under the cluster root with no sibling
    // ghosts - the retirement already unlinked the hole; the identity
    // copy preserves that linkage verbatim.
    Check(s.hierarchy[0].firstChild == 2 && s.hierarchy[2].parent == 0 &&
              s.hierarchy[2].nextSibling == -1 && s.hierarchy[0].nextSibling == -1,
          "holedresolve.links-skipped-hole");
    Check(s.metadata.size() > 2 && s.metadata[2].uuid == "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
          "holedresolve.uuid-through-map");
    Check(s.defaultCameraNode == 2, "holedresolve.default-camera-through-map");
}

// Node-first ::tour::World gameplay API: independently create transform nodes,
// add inline (non-catalog) components and retire with generation checks.
// Mesh binding is tested separately through app::AssetManager, since the
// engine has no dependency on the generated project catalog.
void TestGameOwnedNodes() {
    tour::World w;
    const glm::mat4 frame = glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, 5.0f, 6.0f));
    const ::tour::NodeHandle node = w.AddNode(frame);
    Check(w.IsGameNode(node), "game-node: added independently of asset");
    Check(w.m_hierarchy.localTransform[::tour::NodeHandleSlot(node)][3].x == 4.0f,
          "game-node: single local transform");
    Check(w[node].SetPhysicsBody({}) && w[node].SetAudioRoom({}) && w[node].SetTriggerVolume({}),
          "game-node: typed default brace components");
    const ::tour::NodeId slot = ::tour::NodeHandleSlot(node);
    Check(tour::FindPhysicsBody(w.m_hierarchy, slot) && tour::FindAudioRoom(w.m_hierarchy, slot) &&
              tour::FindTriggerVolume(w.m_hierarchy, slot),
          "game-node: inline associations share the same node");
    Check(!FindMesh(w.m_hierarchy, slot), "game-node: no mesh required to create node");
    const auto update = glm::translate(glm::mat4(1.0f), glm::vec3(3.0f, 2.0f, 1.0f));
    Check(w[node].SetLocalTransform(update) && w.m_hierarchy.localTransform[slot][3].x == 3.0f,
          "game-node: transform updated without node replacement");
    Check(w.RemoveNode(node), "game-node: remove");
    Check(!w.IsGameNode(node) && !w.RemoveNode(node) && !w[node].SetPhysicsBody({}),
          "game-node: stale handle cannot mutate deleted node");
    const ::tour::NodeHandle replacement = w.AddNode();
    Check(w.IsGameNode(replacement) && !w.IsGameNode(node) &&
              (::tour::NodeHandleSlot(replacement) != slot || replacement != node),
          "game-node: reusable slot bumps generation");
    // The legacy cluster resolve still destroys direct game nodes
    // until Epoch 6c. A reminted slot must NOT make an old handle live.
    w.ResolveAndFixup_pages();
    Check(!w.IsGameNode(replacement),
          "game-node: legacy resolve explicitly invalidates old handles");
    const ::tour::NodeHandle afterResolve = w.AddNode();
    Check(w.IsGameNode(afterResolve) && !w.IsGameNode(replacement),
          "game-node: no handle ABA across full scene resolve");

    // EXPLICIT PARENTING (the flat-world contract): a live parent links
    // the child under it with a parent-RELATIVE frame; a stale parent
    // handle is a refusal; the default stays root-level.
    const ::tour::NodeHandle parentNode =
        w.AddNode(glm::translate(glm::mat4(1.0f), glm::vec3(1, 0, 0)));
    Check(w.IsGameNode(parentNode) &&
              w.m_hierarchy.hierarchy[::tour::NodeHandleSlot(parentNode)].parent == -1,
          "game-node: default spawn stays root-level");
    const glm::mat4 rel = glm::translate(glm::mat4(1.0f), glm::vec3(0, 2, 0));
    const ::tour::NodeHandle childNode = w.AddNode(rel, parentNode);
    Check(w.IsGameNode(childNode) &&
              w.m_hierarchy.hierarchy[::tour::NodeHandleSlot(childNode)].parent ==
                  int(::tour::NodeHandleSlot(parentNode)),
          "game-node: explicit parent links");
    ::tour::recalculateGlobalTransforms(w.m_hierarchy);
    const glm::vec3 childPos =
        glm::vec3(w.m_hierarchy.globalTransform[::tour::NodeHandleSlot(childNode)][3]);
    Check(childPos.x == 1.0f && childPos.y == 2.0f && childPos.z == 0.0f,
          "game-node: parent-relative frame composes");
    Check(w.m_hierarchy.hierarchy[::tour::NodeHandleSlot(parentNode)].firstChild ==
              int(::tour::NodeHandleSlot(childNode)),
          "game-node: parent child-chain maintained");
    // Stale parent: remove it, then attempt a parented spawn through the
    // dead handle — refused, nothing spawned.
    const ::tour::NodeHandle stale = parentNode;
    Check(w.RemoveNode(parentNode), "game-node: parent removed");
    const ::tour::NodeHandle orphan = w.AddNode(rel, stale);
    Check(orphan == ::tour::kNodeInvalidHandle && !w.IsGameNode(orphan),
          "game-node: stale parent refused");
}

// Renderer instances can survive a scene switch. Two newly constructed
// worlds used to publish the same revision (1) after their first rebuild,
// making the renderer reuse the previous scene's chart-transform buffer.
void TestLightmapChartRevisionAcrossWorlds() {
    tour::World first;
    tour::World second;
    first.RebuildLightmapChartTable();
    const uint64_t firstRevision = first.lmChartVersion;
    second.RebuildLightmapChartTable();
    Check(firstRevision != 0 && second.lmChartVersion != 0 &&
              firstRevision != second.lmChartVersion,
          "lightmap.revision-distinguishes-scene-switch");
    first.RebuildLightmapChartTable();
    Check(first.lmChartVersion != firstRevision && first.lmChartVersion != second.lmChartVersion,
          "lightmap.revision-distinguishes-rebuild");
}

} // namespace

// ---------------------------------------------------------------------------
// FLAT WORLD (no synthetic root): the ::tour::World is a container, not a node.
// Top level = every live root of every merged cluster scene, parent
// relationships preserved verbatim, ownership = the REGION set.
// ---------------------------------------------------------------------------
void TestFlatWorldResolve() {
    using namespace smvk;

    // (1) ONE scene: ids, parents, levels preserved verbatim; no extra
    // node; the root registers as the ownership region.
    {
        ::tour::World w;
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const int r = addNode(c->m_hierarchy, -1, 0);
        const int m1 = addNode(c->m_hierarchy, r, 1);
        const int m2 = addNode(c->m_hierarchy, r, 1);
        ::tour::MarkSubtreeStatic(c->m_hierarchy, r);
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.hierarchy.size() == 3, "flatworld.single.no-synthetic-root");
        Check(w.m_hierarchy.hierarchy[size_t(r)].parent == -1, "flatworld.single.root-parent-kept");
        Check(w.m_hierarchy.hierarchy[size_t(m1)].parent == r &&
                  w.m_hierarchy.hierarchy[size_t(m2)].parent == r,
              "flatworld.single.children-kept");
        Check(w.m_hierarchy.hierarchy[size_t(r)].level == 0 &&
                  w.m_hierarchy.hierarchy[size_t(m1)].level == 1,
              "flatworld.single.levels-verbatim");
        Check(w.RegionForNode(::tour::NodeId(r)) != nullptr &&
                  w.RegionForNode(::tour::NodeId(m1)) != nullptr &&
                  ::tour::NodeHandleSlot(w.RegionForNode(::tour::NodeId(m1))->root) == uint32_t(r),
              "flatworld.single.region-owned");
    }

    // (2) TWO scenes (the legacy merge): both preserved, roots
    // independent, each root its own region.
    {
        ::tour::World w;
        auto a = std::make_unique<::tour::WorldPage>(nullptr);
        a->SetOfflineMode(true);
        const int ar = addNode(a->m_hierarchy, -1, 0);
        const int ac = addNode(a->m_hierarchy, ar, 1);
        auto b = std::make_unique<::tour::WorldPage>(nullptr);
        b->SetOfflineMode(true);
        const int br = addNode(b->m_hierarchy, -1, 0);
        const int bc = addNode(b->m_hierarchy, br, 1);
        ::tour::WorldPage* bp = b.get();
        w.RegisterPage(std::move(a));
        w.RegisterPage(std::move(b));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.hierarchy.size() == 4, "flatworld.two.node-count");
        Check(w.m_hierarchy.hierarchy[0].parent == -1 && w.m_hierarchy.hierarchy[2].parent == -1,
              "flatworld.two.roots-independent");
        Check(w.m_hierarchy.hierarchy[1].parent == 0 && w.m_hierarchy.hierarchy[3].parent == 2,
              "flatworld.two.children-kept");
        Check(w.RegionForNode(::tour::NodeId(0)) != nullptr &&
                  w.RegionForNode(::tour::NodeId(2)) != nullptr &&
                  w.RegionForNode(::tour::NodeId(0))->id != w.RegionForNode(::tour::NodeId(2))->id,
              "flatworld.two.regions-distinct");
        // Unload B: only B's nodes leave; A keeps its ids (the identity
        // fast path re-engages with ONE content cluster).
        w.UnloadCluster(*bp);
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.hierarchy.size() == 2 && w.m_hierarchy.hierarchy[0].parent == -1 &&
                  w.m_hierarchy.hierarchy[1].parent == 0,
              "flatworld.two.unload-only-owned");
    }

    // (3) MULTI-ROOT cluster scene: EVERY root stays independent and
    // registers its own region (not just the first live slot).
    {
        ::tour::World w;
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const int r1 = addNode(c->m_hierarchy, -1, 0);
        const int r1c = addNode(c->m_hierarchy, r1, 1);
        const int r2 = addNode(c->m_hierarchy, -1, 0); // second authored root
        const int r2c = addNode(c->m_hierarchy, r2, 1);
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.hierarchy.size() == 4, "flatworld.multiroot.node-count");
        Check(w.m_hierarchy.hierarchy[size_t(r1)].parent == -1 &&
                  w.m_hierarchy.hierarchy[size_t(r2)].parent == -1,
              "flatworld.multiroot.roots-independent");
        Check(w.m_hierarchy.hierarchy[size_t(r2c)].parent == r2,
              "flatworld.multiroot.second-subtree-kept");
        Check(w.RegionForNode(::tour::NodeId(r2)) != nullptr &&
                  ::tour::NodeHandleSlot(w.RegionForNode(::tour::NodeId(r2c))->root) ==
                      uint32_t(r2),
              "flatworld.multiroot.every-root-registers");
        // Full traversal reaches every live node from the roots.
        size_t reached = 0;
        for (size_t n = 0; n < w.m_hierarchy.hierarchy.size(); ++n)
            if (w.m_hierarchy.hierarchy[n].parent == -1)
                ++reached;
        Check(reached == 2, "flatworld.multiroot.traverse-all-roots");
    }

    // (4) ::tour::config::Runtime spawn: root-level by default, and NO existing node's
    // parent changes (no synthetic reparenting at resolve).
    {
        ::tour::World w;
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const int r = addNode(c->m_hierarchy, -1, 0);
        const int m = addNode(c->m_hierarchy, r, 1);
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        std::vector<int> parentsBefore(w.m_hierarchy.hierarchy.size());
        for (size_t n = 0; n < w.m_hierarchy.hierarchy.size(); ++n)
            parentsBefore[n] = w.m_hierarchy.hierarchy[n].parent;
        const glm::mat4 frame = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 3.0f));
        const ::tour::NodeId decalNode = w.CreateDecalAt(frame, ::tour::SceneDecal{});
        Check(decalNode != UINT32_MAX && w.m_hierarchy.hierarchy[size_t(decalNode)].parent == -1,
              "flatworld.spawn-root-level");
        for (size_t n = 0; n < parentsBefore.size(); ++n)
            if (int(n) != int(decalNode))
                Check(w.m_hierarchy.hierarchy[n].parent == parentsBefore[n],
                      "flatworld.spawn-no-reparent");
        // The durable-side resolve keeps the spawn root-level too.
        w.ResolveAndFixup_pages();
        Check(w.m_hierarchy.hierarchy[size_t(decalNode)].parent == -1,
              "flatworld.spawn-resolve-stays-root");
    }
}

// ---------------------------------------------------------------------------
// STATIC-CULL ADOPTION GUARD: the baked tree installs only while the
// world's static geometry/transform/hierarchy state matches the cook's
// fold. The baked tree is forged with maxLeafSize=1 (a distinguishable
// node count vs the rebuild's 4) so adoption vs rebuild is observable
// through the public tree.
// ---------------------------------------------------------------------------
void TestStaticBvhAdoptionGuard() {
    using namespace smvk;
    // 6 static mesh rows under one root (7 nodes): enough prims that
    // leafSize 1 (~11 nodes) and the rebuild's leafSize 4 (~3 nodes)
    // are unambiguous.
    auto mkBaked = [](::tour::WorldPage*& out) {
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const int r = addNode(c->m_hierarchy, -1, 0);
        std::vector<uint32_t> meshNodes;
        for (int i = 0; i < 6; ++i) {
            const int n = addNode(c->m_hierarchy, r, 1);
            const auto mh = c->staticMeshes.create(::tour::StaticMesh{});
            SetMesh(c->m_hierarchy, ::tour::NodeId(n), mh.index());
            meshNodes.push_back(uint32_t(n));
        }
        ::tour::MarkSubtreeStatic(c->m_hierarchy, r);
        ::tour::recalculateGlobalTransforms(c->m_hierarchy);
        // Forge the cooked section by hand (the serializer lane has its
        // own round-trip tests; this pins the WORLD-side guard).
        std::vector<::tour::Partition> prims;
        std::vector<::tour::StaticCullRow> rows;
        for (uint32_t n : meshNodes) {
            const ::tour::MeshRow* row = FindMesh(c->m_hierarchy, ::tour::NodeId(n));
            const ::tour::StaticMesh* mesh =
                row ? c->staticMeshes.get(c->staticMeshes.getHandle(row->mesh)) : nullptr;
            if (!row || !mesh)
                continue;
            rows.push_back(
                ::tour::StaticCullRow{n, mesh->geometry.aabbMin, mesh->geometry.aabbMax});
            const ::tour::Aabb local{mesh->geometry.aabbMin, mesh->geometry.aabbMax};
            ::tour::Aabb world = ::tour::Aabb::empty();
            const glm::mat4& model = c->m_hierarchy.globalTransform[n];
            const glm::vec3 corners[8] = {
                {local.mn.x, local.mn.y, local.mn.z},
                {local.mn.x, local.mn.y, local.mx.z},
                {local.mn.x, local.mx.y, local.mn.z},
                {local.mn.x, local.mx.y, local.mx.z},
                {local.mx.x, local.mn.y, local.mn.z},
                {local.mx.x, local.mn.y, local.mx.z},
                {local.mx.x, local.mx.y, local.mn.z},
                {local.mx.x, local.mx.y, local.mx.z},
            };
            for (const auto& corner : corners)
                world.expand(glm::vec3(model * glm::vec4(corner, 1.0f)));
            prims.push_back(::tour::Partition{world, world.centroid(), n});
        }
        ::tour::BvhTree tree;
        const uint32_t N = uint32_t(prims.size());
        tree.primIndices.resize(N);
        for (uint32_t i = 0; i < N; ++i)
            tree.primIndices[i] = i;
        if (N > 0)
            ::tour::buildRecursive(tree, prims, 0, N, /*maxLeafSize=*/1);
        tree.primToNode.resize(N);
        for (uint32_t slot = 0; slot < N; ++slot)
            tree.primToNode[slot] = prims[tree.primIndices[slot]].node;
        std::vector<int32_t> parents;
        for (const NodeLinks& h : c->m_hierarchy.hierarchy)
            parents.push_back(h.parent);
        c->cookedStaticBvh = tree;
        c->cookedStaticBvhStateHash =
            ::tour::StaticCullStateHash(parents.data(),
                                        c->m_hierarchy.localTransform.data(),
                                        uint32_t(c->m_hierarchy.hierarchy.size()),
                                        rows.data(),
                                        uint32_t(rows.size()));
        c->cookedStaticBvhNodeCount = uint32_t(c->m_hierarchy.hierarchy.size());
        out = c.get();
        return c;
    };

    // (a) Unchanged world: the baked tree is ADOPTED (the leafSize-1
    // shape lands; the seed is consumed).
    {
        ::tour::World w;
        ::tour::WorldPage* cp = nullptr;
        auto c = mkBaked(cp);
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.HasStaticBvh() && w.EnsureStaticBvh().nodes.size() > 8,
              "bvhguard.unchanged-adopted");
        Check(cp->cookedStaticBvh.nodes.empty() && cp->cookedStaticBvhStateHash == 0,
              "bvhguard.unchanged-seed-consumed");
        // A runtime append (the dynamic spawn cluster) resolves through
        // the rebuild — culling stays CORRECT (the flat-world prefix
        // contract: appended nodes never invalidate the baked asset).
        const glm::mat4 frame = glm::translate(glm::mat4(1.0f), glm::vec3(5.0f, 0.0f, 0.0f));
        (void)w.CreateDecalAt(frame, ::tour::SceneDecal{});
        w.ResolveAndFixup_pages();
        Check(w.HasStaticBvh(), "bvhguard.append-still-culls");
    }

    // (b) Edited local transform BEFORE the first resolve: stale tree
    // rejected (the rebuild shape lands, the seed consumed).
    {
        ::tour::World w;
        ::tour::WorldPage* cp = nullptr;
        auto c = mkBaked(cp);
        glm::mat4 moved(1.0f);
        moved[3] = glm::vec4(2.0f, 0.0f, 0.0f, 1.0f);
        cp->m_hierarchy.localTransform[2] = moved; // a static mesh node's local
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.HasStaticBvh() && w.EnsureStaticBvh().nodes.size() <= 8,
              "bvhguard.transform-edit-rejected");
        Check(cp->cookedStaticBvh.nodes.empty(), "bvhguard.transform-edit-consumed");
    }

    // (c) Reparented static mesh BEFORE the first resolve: rejected.
    {
        ::tour::World w;
        ::tour::WorldPage* cp = nullptr;
        auto c = mkBaked(cp);
        // The structural edit the fold must catch (no public scene
        // reparent mutator — the editor owns that lane; the field write
        // is the minimal honest probe of the hierarchy fold).
        cp->m_hierarchy.hierarchy[3].parent = 1;
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.HasStaticBvh() && w.EnsureStaticBvh().nodes.size() <= 8,
              "bvhguard.reparent-rejected");
    }

    // (d) Changed static mesh binding BEFORE the first resolve: the row
    // bytes differ (a different AABB) — rejected.
    {
        ::tour::World w;
        ::tour::WorldPage* cp = nullptr;
        auto c = mkBaked(cp);
        ::tour::StaticMesh other{};
        other.geometry.aabbMin = {-4.0f, -4.0f, -4.0f};
        other.geometry.aabbMax = {4.0f, 4.0f, 4.0f};
        const auto mh = cp->staticMeshes.create(std::move(other));
        SetMesh(cp->m_hierarchy, ::tour::NodeId(2), mh.index());
        w.RegisterPage(std::move(c));
        w.ResolveAndFixup_pages();
        Check(w.HasStaticBvh() && w.EnsureStaticBvh().nodes.size() <= 8,
              "bvhguard.geometry-change-rejected");
    }
}

// The incremental streaming fold: MergePage appends a freshly registered
// page into the merged scene (no full re-fold), UnmergePage retires one
// page's nodes + location entries (no survivor compaction), and a single
// RebuildDerivedCaches per batch re-derives the caches. GPU-less.
void TestIncrementalMergeUnmerge() {
    using namespace smvk;
    auto makePage = [](::tour::WorldPage*& out, int nodes) {
        auto p = std::make_unique<::tour::WorldPage>(nullptr);
        p->SetOfflineMode(true);
        out = p.get();
        for (int n = 0; n < nodes; ++n) {
            const int root = addNode(p->m_hierarchy, -1, 0);
            const auto mh = p->staticMeshes.create(::tour::StaticMesh{});
            SetMesh(p->m_hierarchy, ::tour::NodeId(root), mh.index());
            ::tour::Material matDef{};
            matDef.rebuildPipeline();
            const auto math = p->materials.create(std::move(matDef));
            SetMaterial(p->m_hierarchy, ::tour::NodeId(root), math.index());
            ::tour::MarkSubtreeStatic(p->m_hierarchy, root);
        }
        return p;
    };

    ::tour::World w;
    ::tour::WorldPage* aPtr = nullptr;
    w.RegisterPage(makePage(aPtr, 1));
    w.ResolveAndFixup_pages();
    const size_t aNodes = w.m_hierarchy.hierarchy.size();
    const size_t aMeshRows = w.m_hierarchy.tables.meshes.size();
    Check(aNodes >= 1 && aMeshRows == 1 && w.meshLocations.size() == 1 &&
              w.materialLocations.size() == 1,
          "incr.entry-resolved");
    Check(w.HasStaticBvh() && w.EnsureStaticBvh().primIndices.size() == 1, "incr.entry-static-bvh");

    // Stream in page B (incremental fold, ordinal 1).
    ::tour::WorldPage* bPtr = nullptr;
    w.RegisterPage(makePage(bPtr, 1));
    w.MergePage(*bPtr, 1, false);
    w.RebuildDerivedCaches();
    Check(w.m_hierarchy.hierarchy.size() > aNodes, "incr.merge-appended-nodes");
    Check(w.m_hierarchy.tables.meshes.size() == aMeshRows + 1, "incr.merge-appended-mesh-row");
    Check(w.meshLocations.size() == 2 && w.materialLocations.size() == 2,
          "incr.merge-location-tables");
    Check(w.pageMergedNodes.size() == 2, "incr.merge-node-map-grown");
    // The draw list is the concatenation of per-page material-sorted chunks
    // (materials are per-page, so global material order == chunk order).
    Check(w.drawItems.size() == 2 && std::is_sorted(w.drawItems.begin(),
                                                    w.drawItems.end(),
                                                    [](const ::tour::World::RenderItem& a,
                                                       const ::tour::World::RenderItem& b) {
                                                        return a.material < b.material;
                                                    }),
          "incr.merge-draw-list");
    // Per-page static-cull subtrees: one root per page, one prim per page.
    Check(w.HasStaticBvh() && w.EnsureStaticBvh().primIndices.size() == 2 &&
              w.staticBvhPageRoots_.size() == 2 && w.staticBvhPageRoots_[0] != UINT32_MAX &&
              w.staticBvhPageRoots_[1] != UINT32_MAX,
          "incr.merge-static-bvh-forest");

    // Unmerge B: its nodes retire + its rows drop; A's entries survive.
    w.UnmergePage(*bPtr);
    w.RebuildDerivedCaches();
    Check(w.pages.size() == 1 && w.pageMergedNodes.size() == 1, "incr.unmerge-erased");
    Check(w.m_hierarchy.tables.meshes.size() == aMeshRows, "incr.unmerge-dropped-rows");
    Check(w.drawItems.size() == 1, "incr.unmerge-draw-list");
    // B's location entries are dead (null cluster), NOT compacted — A's
    // surviving world indices stay put.
    Check(w.meshLocations.size() == 2 && w.meshLocations[0].cluster == aPtr &&
              w.meshLocations[1].cluster == nullptr,
          "incr.unmerge-survivor-locations");
    Check(w.materialLocations.size() == 2 && w.materialLocations[0].cluster == aPtr &&
              w.materialLocations[1].cluster == nullptr,
          "incr.unmerge-survivor-materials");
    // B's subtree root drops from the forest; its prims are orphaned (not
    // compacted) so A's subtree node indices stay valid.
    Check(w.HasStaticBvh() && w.staticBvhPageRoots_.size() == 1 &&
              w.EnsureStaticBvh().primIndices.size() == 2,
          "incr.unmerge-static-bvh");

    // Re-merge a FRESH page at the same ordinal B held: its stable
    // pageOrdinal differs, so the dedup key cannot collide with B's
    // (erased) entries.
    ::tour::WorldPage* cPtr = nullptr;
    w.RegisterPage(makePage(cPtr, 1));
    w.MergePage(*cPtr, 1, false);
    w.RebuildDerivedCaches();
    Check(w.m_hierarchy.tables.meshes.size() == aMeshRows + 1, "incr.remerge-appended-mesh-row");
    Check(w.meshLocations.size() == 3 && w.materialLocations.size() == 3,
          "incr.remerge-location-tables");
    // A's node still resolves its own (surviving) mesh index 0.
    const ::tour::MeshRow* aRow = nullptr;
    for (const ::tour::MeshRow& row : w.m_hierarchy.tables.meshes)
        if (row.mesh == 0)
            aRow = &row;
    Check(aRow != nullptr && w.meshLocations[aRow->mesh].cluster == aPtr,
          "incr.remerge-entry-intact");

    // Streamed district slots are reusable even between two live pages.
    // Regular unmerge tombstones above remain reserved.
    cPtr->streamedDistrict = true;
    const auto mat = cPtr->materials.getHandle(0);
    const auto layer = cPtr->materials.create(::tour::Material{});
    cPtr->materials.get(mat)->values.layerMaterials = {int(layer.index()), -1, -1, 2};
    ::tour::WorldPage* survivor = nullptr;
    w.RegisterPage(makePage(survivor, 1));
    w.MergePage(*survivor, 2, false);
    w.RebuildDerivedCaches();
    const auto layerSlot = cPtr->materials.get(mat)->values.layerMaterials.x;
    const auto origId = w.gpuScenePageIds.at(cPtr);
    Check(layerSlot == 4 && w.materialLocations[layerSlot].handle == layer, "stream.local-layer");
    bool valid = true;
    for (int i = 0; i < 16; ++i) {
        auto parked = w.DetachStreamedPage(*cPtr);
        w.RebuildDerivedCaches(true);
        valid &= parked.get() == cPtr && !cPtr->world && !w.gpuScenePageIds.contains(cPtr) &&
                 w.StreamMeshCount() == 3 && w.meshLocations[3].cluster == survivor &&
                 !w.meshLocations[2].cluster && w.drawItems.size() == 2;
        w.RegisterPage(std::move(parked));
        w.MergePage(*cPtr, 2, false);
        w.RebuildDerivedCaches(true);
        const auto id = cPtr->materials.get(mat)->values.layerMaterials.x;
        valid &= w.meshLocations.size() == 4 && w.meshLodInfos.size() == 4 &&
                 w.meshLocations[2].cluster == cPtr && w.meshLocations[3].cluster == survivor &&
                 w.gpuScenePageIds.at(cPtr) != origId && w.materialLocations.size() == 5 &&
                 id == layerSlot && w.materialLocations[layerSlot].handle == layer &&
                 w.drawItems.size() == 3;
    }
    Check(valid, "stream.reactivate-without-growing-or-remapping-survivors");
    Check(w.RetainPage(*cPtr), "stream.pin");
    Check(!w.DetachStreamedPage(*cPtr) && w.retainedPages.size() == 1, "stream.no-double-owner");
    Check(w.ReleasePage(*cPtr) && w.retainedPages.empty(), "stream.unpin");
}

static void TestRenderPoseSnapshot() {
    tour::World source;
    tour::World target;
    const ::tour::NodeHandle src = source.AddNode();
    const ::tour::NodeHandle dst = target.AddNode();
    const ::tour::NodeHandle srcNodes[] = {src};
    const ::tour::NodeHandle dstNodes[] = {dst};
    auto previous = tour::RenderPoseSnapshot::Capture(source.m_hierarchy, srcNodes, 10);
    Check(source.SetNodePosition(src, glm::vec3(8, 0, 0)), "snapshot.source-move");
    auto current = tour::RenderPoseSnapshot::Capture(source.m_hierarchy, srcNodes, 11);
    Check(previous.has_value() && current.has_value(), "snapshot.capture");
    if (!previous || !current)
        return;
    Check(previous->Tick() == 10 && current->Tick() == 11, "snapshot.explicit-ticks");
    Check(tour::RenderPoseSnapshot::PublishInterpolated(
              target.m_hierarchy, dstNodes, *previous, *current, 0.25),
          "snapshot.publish");
    Check(std::abs(target.m_hierarchy.localTransform[::tour::NodeHandleSlot(dst)][3].x - 2.0f) <
              1e-5f,
          "snapshot.interpolated-target");
    Check(std::abs(source.m_hierarchy.localTransform[::tour::NodeHandleSlot(src)][3].x - 8.0f) <
              1e-5f,
          "snapshot.simulation-unchanged");
    Check(tour::RenderPoseSnapshot::PublishInterpolated(
              target.m_hierarchy, dstNodes, *previous, *current, 0.0),
          "snapshot.repeated-publication");
    Check(std::abs(target.m_hierarchy.localTransform[::tour::NodeHandleSlot(dst)][3].x) < 1e-5f,
          "snapshot.previous-endpoint");
    Check(target.RemoveNode(dst), "snapshot.retire-target");
    Check(!tour::RenderPoseSnapshot::PublishInterpolated(
              target.m_hierarchy, dstNodes, *previous, *current, 0.5),
          "snapshot.stale-target-rejected");
}

// This target links only engine. Both detached calls and actual dispatches
// must link without constructing any of the application's catalog services.
void TestWorldAssetService() {
    struct Fake final : tour::WorldAssetService {
        tour::World& world;
        unsigned& destructions;
        app::MeshHandle mesh{};
        app::LutHandle lut{};
        Fake(tour::World& w, unsigned& count) : world(w), destructions(count) {}
        ~Fake() override {
            ++destructions;
            Check(world.retainedPages.empty(), "service.cleanup-world-still-live");
        }
        app::MeshHandle LoadMesh(uint64_t key, std::string& err) override {
            err.clear();
            if (key == 3)
                mesh = {world.ReserveAssetGeneration()};
            return mesh;
        }
        bool MeshValid(app::MeshHandle h) const override {
            return mesh && h == mesh;
        }
        uint32_t MeshWorldIndex(app::MeshHandle) const override {
            return UINT32_MAX;
        }
        bool UnloadMesh(app::MeshHandle h) override {
            if (!MeshValid(h))
                return false;
            mesh = {};
            return true;
        }
        app::LutHandle LoadLut(uint64_t key, std::string& err) override {
            err.clear();
            if (key == 5)
                lut = {world.ReserveAssetGeneration()};
            return lut;
        }
        bool SetLut(app::LutHandle h) override {
            return lut && h == lut;
        }
        bool UnloadLut(app::LutHandle h) override {
            if (!SetLut(h))
                return false;
            lut = {};
            return true;
        }
    };
    unsigned released = 0;
    {
        auto world = std::make_unique<tour::World>();
        auto& w = *world;
        std::string err;
        const auto node = w.AddNode();
        Check(!w.HasAssetService() && !w.LoadMesh(3, err) &&
                  err == "World has no attached AssetManager" && !w.UnloadMesh({1}) &&
                  !w[node].SetMesh({1}),
              "service.detached-mesh");
        Check(!w.LoadLut(5, err) && err == "World has no attached catalog asset service" &&
                  !w.SetLut({1}) && !w.UnloadLut({1}),
              "service.detached-lut");
        w.OwnGameAssets(std::make_unique<Fake>(w, released));
        const auto old = w.LoadMesh(3, err);
        const auto oldLut = w.LoadLut(5);
        Check(w.HasAssetService() && old && oldLut && err.empty() && w.SetLut(oldLut) &&
                  !w[node].SetMesh(old),
              "service.attach-and-reject-parked-mesh");
        w.OwnGameAssets(std::make_unique<Fake>(w, released));
        const auto mesh = w.LoadMesh(3);
        const auto lut = w.LoadLut(5, err);
        Check(released == 1 && mesh && lut && !w.UnloadMesh(old) && !w.SetLut(oldLut) &&
                  w.UnloadMesh(mesh) && !w.UnloadMesh(mesh) && w.UnloadLut(lut) &&
                  !w.UnloadLut(lut),
              "service.replacement-stale-handles");
        w.OwnGameAssets(nullptr);
        w.OwnGameAssets(nullptr);
        Check(released == 2 && !w.HasAssetService() && w.IsGameNode(node), "service.detach-once");
        w.OwnGameAssets(std::make_unique<Fake>(w, released));
    }
    Check(released == 3, "service.world-teardown-once");
}

int main() {
    TestRenderFlagLists();
    TestWorldAssetService();
    {
        using Span = tour::SkinOutputSpan;
        Span span;
        Check(!span.HalfBytes() && !span.HistoryMatches(span), "skin.empty-no-history");
        Check(span.Include(100, 16 * Span::Stride) && span.Include(12, 48 * Span::Stride) &&
                  span.first == 12 && span.end == 116 && span.HalfBytes() == 104 * Span::Stride,
              "skin.cover-both-pages-unordered");
        const auto previous = span;
        Span reordered;
        Check(reordered.Include(12, 48 * Span::Stride) &&
                  reordered.Include(100, 16 * Span::Stride) && reordered.HistoryMatches(span),
              "skin.same-ranges-same-layout");
        Check(!span.Include(42, 0) && !span.Include(40, Span::Stride + 1) &&
                  !span.Include(UINT32_MAX - 1, 2 * Span::Stride) &&
                  !span.Include(1u << 26, Span::Stride) && span.HistoryMatches(previous),
              "skin.reject-invalid-span-atomically");
        Check(span.Include(120, 12 * Span::Stride) && !span.HistoryMatches(previous),
              "skin.invalidate-motion-on-growth");
    }

    TestRenderPoseSnapshot();
    TestSingleClusterBulkResolve();
    TestSceneNodeBudget();
    TestAffineBounds();
    TestSelectionBounds();
    TestUnloadAndDynamicCluster();
    TestDecalEntities();
    TestAudioSourceEntities();
    TestMeshEntitiesAndAnimators();
    TestMaterialInstances();
    TestMaterialShaderFamily();
    TestBakePayloadChannel();
    TestEnvZones();
    TestActiveEnvironmentFirstWins();
    TestResolveCarriesInlineTables();
    TestResolveHoledCluster();
    TestSchemaAssocFold();
    TestLightmapChartRevisionAcrossWorlds();
    TestGameOwnedNodes();
    TestFlatWorldResolve();
    TestLocalShadowCandidates();
    TestStaticBvhAdoptionGuard();
    TestIncrementalMergeUnmerge();
    std::cout << (g_failures == 0 ? "ALL PASS" : "FAILURES") << " (" << g_checks << " checks)\n";
    return g_failures == 0 ? 0 : 1;
}
