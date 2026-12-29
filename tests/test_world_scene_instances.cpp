// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// No Vulkan context required. Exercise the direct World instance path,
// non-WorldPage leases, unchanged survivor node handles and failure gates.
#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/asset_residency.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/scene_tables.h>
#include <Engine/WorldPartition/DirectMapSceneStreaming.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

static int checks = 0, failures = 0;
#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(cond)) {                                                                             \
            ++failures;                                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                          \
    } while (0)

// Time the render-thread fold alone. Use a sorted synthetic resident draw
// list and real streamed mesh instances. File I/O, resolver work and
// retirement run outside the measured interval.
static void BenchPublication(unsigned pages, size_t resident) {
    namespace wp = tour::worldpartition;
    using Clock = std::chrono::steady_clock;
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    tour::World world;
    const auto mesh = page->staticMeshes.create(tour::StaticMesh{});
    world.meshLocations.push_back({page.get(), mesh});
    auto source = std::make_shared<tour::TransformHierarchy>();
    const int root = addNode(*source, -1, 0);
    for (unsigned i = 0; i < 32; ++i)
        CHECK(SetMesh(*source, tour::NodeId(addNode(*source, root, 1)), 0));
    tour::CompiledMapTiles map{};
    map.world = 300;
    for (unsigned x = 0; x < pages; ++x)
        map.tiles[{int(x), 0}] = {
            {x + 1, 9001, glm::translate(glm::dmat4(1), glm::dvec3(256.0 * x, 0, 0))}};
    tour::PakWriter writer;
    CHECK(tour::AddMapTiles(writer, map));
    auto image = writer.Finalize();
    std::string err;
    auto reader = tour::PakReader::Open(image, err);
    CHECK(reader);
    if (!reader)
        return;
    wp::DirectMapSceneStreaming stream(world,
                                       [&](uint64_t, wp::DirectScenePayload& p, std::string&) {
                                           p.scene = source;
                                           p.resources.mesh = {0};
                                           return true;
                                       });
    CHECK(stream.BindMap(*reader, map.world));
    stream.Provider().SetMaxNewRequestsPerFrame(pages);
    wp::WorldPartition partition;
    partition.AddProvider(&stream.Provider());
    wp::StreamingInterest area{};
    area.world = map.world;
    area.position = glm::dvec3(128, 0, 128);
    area.radiusMeters = 256.0 * pages;
    area.layerMask = wp::StreamLayerBit(wp::StreamLayer::Scene);

    // High node slots keep the synthetic rows disjoint from the streamed nodes.
    world.drawItems.reserve(resident + pages * 32);
    for (size_t i = 0; i < resident; ++i)
        world.drawItems.push_back(
            {.node = tour::NodeId(1'000'000 + i), .mesh = 0, .material = uint32_t(i / 16)});
    std::vector<double> samples;
    uint64_t revisions = 0;
    for (uint64_t cycle = 0; cycle <= 24; ++cycle) {
        partition.SetInterests(&area, 1);
        partition.UpdateFrame(3 * cycle + 1);
        stream.WaitForWorkerIdle();
        auto before = world.gpuSceneTopologyRevision;
        const auto start = Clock::now();
        partition.UpdateFrame(3 * cycle + 2);
        const auto elapsed =
            std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (cycle)
            samples.push_back(elapsed);
        revisions = world.gpuSceneTopologyRevision - before;
        if (stream.ActiveTileCount() != pages)
            std::fprintf(stderr,
                         "cycle=%llu pending=%zu error=%s\n",
                         static_cast<unsigned long long>(cycle),
                         stream.Provider().PendingCount(),
                         stream.LastError().c_str());
        CHECK(stream.ActiveTileCount() == pages);
        CHECK(world.drawItems.size() == resident + pages * 32);
        CHECK(world.itemFlags.size() == world.drawItems.size());
        CHECK(world.lodChains.size() == 1);
        partition.SetInterests(nullptr, 0);
        partition.UpdateFrame(3 * cycle + 3);
        CHECK(world.drawItems.size() == resident);
        CHECK(stream.ActiveTileCount() == 0);
        // No GPU submissions in this fixture. A real host waits for the fence.
        for (unsigned x = 0; x < pages; ++x)
            stream.Provider().CompleteRetirement({map.world, {int(x), 0}});
    }
    partition.ClearProviders();
    CHECK(stream.UnbindMap());
    std::sort(samples.begin(), samples.end());
    std::printf("resident=%zu pages=%u revisions=%llu publish p50=%.3f p95=%.3f ms\n",
                resident,
                pages,
                static_cast<unsigned long long>(revisions),
                (samples[11] + samples[12]) * .5,
                samples[22]);
}

// A failed placement can roll back earlier placements in its own tile
// without losing either neighbouring tile or publishing a partial draw list.
static void CheckPublicationRollback() {
    namespace wp = tour::worldpartition;
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    tour::World world;
    const auto mesh = page->staticMeshes.create(tour::StaticMesh{});
    world.meshLocations.push_back({page.get(), mesh});
    auto source = std::make_shared<tour::TransformHierarchy>();
    CHECK(SetMesh(*source, tour::NodeId(addNode(*source, -1, 0)), 0));
    wp::DirectMapSceneStreaming stream(world,
                                       [&](uint64_t id, wp::DirectScenePayload& p, std::string&) {
                                           p.scene = source;
                                           if (id == 9001)
                                               p.resources.mesh = {0};
                                           return true;
                                       });
    tour::CompiledMapTiles map{};
    map.world = 401;
    for (int x = -1; x <= 1; ++x)
        map.tiles[{x, 0}] = {
            {uint64_t(x + 2), 9001, glm::translate(glm::dmat4(1), glm::dvec3(256.0 * x, 0, 0))}};
    map.tiles[{0, 0}].push_back({4, 9002, glm::dmat4(1)});
    tour::PakWriter writer;
    CHECK(tour::AddMapTiles(writer, map));
    auto bytes = writer.Finalize();
    std::string err;
    auto reader = tour::PakReader::Open(bytes, err);
    CHECK(reader && stream.BindMap(*reader, map.world));
    if (!reader)
        return;
    wp::WorldPartition partition;
    partition.AddProvider(&stream.Provider());
    stream.Provider().SetMaxNewRequestsPerFrame(3);
    wp::StreamingInterest area{};
    area.world = map.world;
    area.radiusMeters = 512;
    area.layerMask = wp::StreamLayerBit(wp::StreamLayer::Scene);
    partition.SetInterests(&area, 1);
    partition.UpdateFrame(1);
    stream.WaitForWorkerIdle();
    stream.Provider().SetMaxNewRequestsPerFrame(0);
    const auto prior = world.gpuSceneTopologyRevision;
    partition.UpdateFrame(2);
    CHECK(stream.LastError().find("resource") != std::string::npos);
    CHECK(world.gpuSceneTopologyRevision == prior + 1);
    CHECK(stream.ActiveTileCount() == 2 && world.worldSceneInstances.Count() == 2);
    CHECK(!stream.Provider().IsResident({map.world, {0, 0}}));
    CHECK(world.drawItems.size() == 2 && world.itemFlags.size() == 2);
    for (const auto& item : world.drawItems)
        CHECK(tour::IsLiveSlot(world.m_hierarchy, item.node));
    partition.SetInterests(nullptr, 0);
    partition.UpdateFrame(3);
    CHECK(world.drawItems.empty() && world.itemFlags.empty());
    partition.ClearProviders();
    CHECK(stream.UnbindMap());
}

static void CheckDrawOrder() {
    tour::World world;
    tour::TransformHierarchy source;
    addNode(source, -1, 0);
    std::string err;
    CHECK(world.SetActiveMapIdentity(77));
    world.BeginSceneTransaction();
    world.BeginSceneTransaction();
    const auto id = world.InstantiateSceneHierarchy(source, 1, glm::dmat4(1), {}, err);
    CHECK(id != 0);
    // Duplicate keys straddle the end of the sorted prefix.
    for (auto material : {1u, 2u, 2u, 3u, 2u, 1u, 4u, 1u})
        world.drawItems.push_back(
            {.node = tour::NodeId(world.drawItems.size() + 100), .mesh = 0, .material = material});
    world.EndSceneTransaction();
    CHECK(world.itemFlags.empty());
    world.EndSceneTransaction();
    const tour::NodeId expected[] = {100, 105, 107, 101, 102, 104, 103, 106};
    CHECK(world.drawItems.size() == std::size(expected));
    for (size_t i = 0; i < std::min(world.drawItems.size(), std::size(expected)); ++i)
        CHECK(world.drawItems[i].node == expected[i]);
    CHECK(world.itemFlags.size() == std::size(expected));
    CHECK(world.RetireSceneHierarchy(id));
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--bench") {
        for (auto resident : {0u, 100000u})
            for (auto pages : {1u, 4u, 12u})
                BenchPublication(pages, resident);
        return failures ? 1 : 0;
    }
    CheckPublicationRollback();
    CheckDrawOrder();
    int loads = 0;
    int unloads = 0;
    tour::AssetResidency store([&](uint64_t id) -> std::shared_ptr<void> {
        if (id == 999)
            return {};
        ++loads;
        return std::shared_ptr<void>(new uint64_t(id), [&](void* p) {
            ++unloads;
            delete static_cast<uint64_t*>(p);
        });
    });
    std::vector<tour::AssetLease> leaseA, leaseB;
    const std::vector<uint64_t> deps{1234, 5678};
    CHECK(store.AcquireAll(deps, leaseA));
    CHECK(store.AcquireAll(deps, leaseB));
    CHECK(loads == 2 && store.IsHeld(1234) && store.IsHeld(5678));
    CHECK(leaseA[0] == leaseB[0]);
    std::vector<tour::AssetLease> unchanged = leaseB;
    CHECK(!store.AcquireAll(std::vector<uint64_t>{5, 999}, unchanged));
    CHECK(unchanged.size() == 2 && !store.IsHeld(5));
    CHECK(loads == 3 && unloads == 1);

    ::tour::TransformHierarchy source;
    const int sr = addNode(source, -1, 0);
    const int child = addNode(source, sr, 1);
    ::tour::setNodeName(source, sr, "Building");
    ::tour::setNodeName(source, child, "Room");
    glm::dmat4 local(1.0);
    local[3][0] = 3.0;
    CHECK(tour::SetLocalTransform(
        source, ::tour::MakeNodeHandle(source, ::tour::NodeId(child)), local));

    tour::World world;
    CHECK(world.SetActiveMapIdentity(100));
    std::string error;
    const uint64_t a =
        world.InstantiateSceneHierarchy(source, 9001, glm::dmat4(1.0), std::move(leaseA), error);
    CHECK(a != 0 && error.empty());
    const auto* ai = world.worldSceneInstances.Find(a);
    CHECK(ai && ai->assets.size() == 2);
    CHECK(world.regions.Find(ai->region, world.m_hierarchy) != nullptr);
    const ::tour::NodeHandle firstRoot = ai->root;
    const ::tour::NodeHandle firstChild = ai->sourceNodes[size_t(child)];
    CHECK(::tour::NodeHandleValid(world.m_hierarchy, firstChild));
    CHECK(world.m_hierarchy.hierarchy[::tour::NodeHandleSlot(firstChild)].parent ==
          int(::tour::NodeHandleSlot(ai->sourceNodes[size_t(sr)])));

    glm::dmat4 secondFrame(1.0);
    secondFrame[3][0] = 128.0;
    const uint64_t b =
        world.InstantiateSceneHierarchy(source, 9001, secondFrame, std::move(leaseB), error);
    CHECK(b && b != a && world.worldSceneInstances.Count() == 2);
    CHECK(!world.SetActiveMapIdentity(101));
    const auto* bi = world.worldSceneInstances.Find(b);
    const ::tour::NodeHandle surviving = bi->sourceNodes[size_t(child)];
    CHECK(::tour::NodeHandleValid(world.m_hierarchy, surviving));
    CHECK(world.RetireSceneHierarchy(a));
    CHECK(!::tour::NodeHandleValid(world.m_hierarchy, firstRoot));
    CHECK(!::tour::NodeHandleValid(world.m_hierarchy, firstChild));
    CHECK(::tour::NodeHandleValid(world.m_hierarchy, surviving));
    CHECK(store.IsHeld(1234) && unloads == 1);

    // Refuse unknown/stale instance IDs and incomplete component publication.
    CHECK(!world.RetireSceneHierarchy(a));
    CHECK(!world.SetActiveMapIdentity(101));
    ::tour::TransformHierarchy drawable;
    int meshNode = addNode(drawable, -1, 0);
    CHECK(SetMesh(drawable, ::tour::NodeId(meshNode), 0));
    const size_t before = world.m_hierarchy.hierarchy.size();
    CHECK(!world.InstantiateSceneHierarchy(drawable, 9010, glm::dmat4(1.0), {}, error));
    CHECK(error.find("binding") != std::string::npos);
    CHECK(world.m_hierarchy.hierarchy.size() == before);
    {
        // Exercise the generic Scene -> World row remapper without a GPU.
        // World::InstantiateSceneHierarchy additionally verifies that each
        // World index resolves to an actually resident mesh/material.
        ::tour::TransformHierarchy mappedTarget;
        tour::RegionRegistry regionStore;
        tour::WorldSceneInstances direct;
        CHECK(direct.SetActiveMap(200));
        tour::WorldSceneResourceMap remap;
        remap.mesh = {77};
        ::tour::TransformHierarchy drawable2;
        const int node = addNode(drawable2, -1, 0);
        CHECK(SetMesh(drawable2, ::tour::NodeId(node), 0));
        const uint64_t instance = direct.Instantiate(
            mappedTarget, regionStore, drawable2, 9020, glm::dmat4(1.0), {}, error, &remap);
        CHECK(instance != 0 && error.empty());
        if (const auto* inst = direct.Find(instance)) {
            const ::tour::NodeId mappedNode =
                ::tour::NodeHandleSlot(inst->sourceNodes[size_t(node)]);
            const auto* binding = FindMesh(mappedTarget, mappedNode);
            CHECK(binding && binding->mesh == 77);
        } else
            CHECK(false);
        CHECK(direct.Retire(mappedTarget, regionStore, instance));
        CHECK(mappedTarget.tables.meshes.empty());
    }
    {
        ::tour::TransformHierarchy cyclic;
        const int root = addNode(cyclic, -1, 0);
        const int nested = addNode(cyclic, root, 1);
        cyclic.hierarchy[root].parent = nested;
        const size_t countBefore = world.m_hierarchy.hierarchy.size();
        CHECK(!world.InstantiateSceneHierarchy(cyclic, 9011, glm::dmat4(1.0), {}, error));
        CHECK(error.find("cycle") != std::string::npos);
        CHECK(world.m_hierarchy.hierarchy.size() == countBefore);
    }
    {
        ::tour::TransformHierarchy dangling;
        const int root = addNode(dangling, -1, 0);
        dangling.hierarchy[root].parent = 9999;
        const size_t countBefore = world.m_hierarchy.hierarchy.size();
        CHECK(!world.InstantiateSceneHierarchy(dangling, 9012, glm::dmat4(1.0), {}, error));
        CHECK(error.find("parent") != std::string::npos);
        CHECK(world.m_hierarchy.hierarchy.size() == countBefore);
    }
    glm::dmat4 bad(1.0);
    bad[3][0] = std::numeric_limits<double>::infinity();
    CHECK(!world.InstantiateSceneHierarchy(source, 9001, bad, {}, error));
    CHECK(error.find("nonfinite") != std::string::npos);

    CHECK(world.RetireSceneHierarchy(b));
    CHECK(unloads == 1); // `unchanged` test vector still holds both leases
    unchanged.clear();
    CHECK(unloads == 3 && !store.IsHeld(1234));
    store.Prune();
    CHECK(world.SetActiveMapIdentity(101));
    CHECK(world.ActiveMapIdentity() == 101);

    // Deleted slot reuse cannot resurrect a stale generation-checked handle.
    const uint64_t c = world.InstantiateSceneHierarchy(source, 9001, glm::dmat4(1.0), {}, error);
    CHECK(c != 0);
    CHECK(!::tour::NodeHandleValid(world.m_hierarchy, firstChild));
    CHECK(world.RetireSceneHierarchy(c));

    // Cooked Map pages can now drive the direct World-owned instance path
    // without allocating a WorldPage or rebuilding all merged Scene nodes.
    {
        namespace wp = tour::worldpartition;
        tour::World mapWorld;
        auto directSource = std::make_shared<::tour::TransformHierarchy>();
        addNode(*directSource, -1, 0);
        int resolveCalls = 0;
        wp::DirectMapSceneStreaming stream(
            mapWorld, [&](uint64_t sceneId, wp::DirectScenePayload& payload, std::string& err) {
                ++resolveCalls;
                if (sceneId != 9001) {
                    err = "unknown Scene ID";
                    return false;
                }
                payload.scene = directSource;
                return true;
            });
        tour::CompiledMapTiles compiled{};
        compiled.world = 300;
        tour::CookedMapPlacement tiled{};
        tiled.mapNodeId = 1;
        tiled.sceneAssetId = 9001;
        tiled.worldTransform = glm::dmat4(1.0);
        compiled.tiles[{0, 0}] = {tiled};
        for (int x = 1; x <= 11; ++x) {
            auto neighbour = tiled;
            neighbour.mapNodeId = uint64_t(2 + x);
            neighbour.worldTransform[3][0] = 256.0 * x;
            compiled.tiles[{x, 0}] = {neighbour};
        }
        tour::CookedMapPlacement persistent = tiled;
        persistent.mapNodeId = 2;
        compiled.persistent = {persistent};
        tour::PakWriter writer;
        CHECK(tour::AddMapTiles(writer, compiled));
        auto bytes = writer.Finalize();
        std::string mapError;
        auto reader = tour::PakReader::Open(bytes, mapError);
        CHECK(reader.has_value());
        if (reader) {
            CHECK(stream.BindMap(*reader, 300));
            CHECK(stream.ActiveMap() == 300 && stream.PersistentInstanceCount() == 1 &&
                  mapWorld.worldSceneInstances.Count() == 1);
            wp::WorldPartition partition;
            partition.AddProvider(&stream.Provider());
            wp::StreamingInterest interest{};
            interest.world = 300;
            interest.position = glm::dvec3(128, 0, 128);
            interest.radiusMeters = 0;
            interest.layerMask = wp::StreamLayerBit(wp::StreamLayer::Scene);
            partition.SetInterests(&interest, 1);
            partition.UpdateFrame(1);   // enqueue the tile read on the worker
            stream.WaitForWorkerIdle(); // read + resolve complete
            partition.UpdateFrame(2);   // fold -> instantiate + activate
            CHECK(stream.ActiveTileCount() == 1 && mapWorld.worldSceneInstances.Count() == 2 &&
                  resolveCalls == 2 && mapWorld.pages.empty());
            // Dropping interest removes only the tiled instance. Persistent
            // placement must survive until the explicit Map unbind.
            partition.SetInterests(nullptr, 0);
            partition.UpdateFrame(3);
            CHECK(stream.ActiveTileCount() == 0 && mapWorld.worldSceneInstances.Count() == 1);
            partition.ClearProviders();
            CHECK(stream.UnbindMap() && stream.PersistentInstanceCount() == 0 &&
                  mapWorld.worldSceneInstances.Count() == 0 && mapWorld.ActiveMapIdentity() == 0 &&
                  mapWorld.pages.empty());
            CHECK(stream.BindMap(*reader, 300));
            partition.AddProvider(&stream.Provider());
            stream.Provider().SetMaxNewRequestsPerFrame(12);
            interest.radiusMeters = 12 * 256;
            partition.SetInterests(&interest, 1);
            partition.UpdateFrame(4); // more than one batch
            stream.WaitForWorkerIdle();
            const auto prior = mapWorld.gpuSceneTopologyRevision;
            partition.UpdateFrame(5); // fold
            CHECK(mapWorld.gpuSceneTopologyRevision == prior + 1);
            stream.DrainCompleted(); // empty fold cannot invalidate the scene
            CHECK(mapWorld.gpuSceneTopologyRevision == prior + 1);
            CHECK(stream.ActiveTileCount() == 12 && stream.InFlightTileCount() == 0 &&
                  mapWorld.worldSceneInstances.Count() == 13 && mapWorld.pages.empty());
            partition.SetInterests(nullptr, 0);
            partition.UpdateFrame(6);
            partition.ClearProviders();
            CHECK(stream.UnbindMap());
        }
    }
    {
        // Source with an unresolved typed GPU resource is never quietly
        // reduced to a hierarchy-only scene.
        namespace wp = tour::worldpartition;
        tour::World mapWorld;
        auto unsupported = std::make_shared<::tour::TransformHierarchy>();
        const int node = addNode(*unsupported, -1, 0);
        CHECK(SetMesh(*unsupported, ::tour::NodeId(node), 0));
        wp::DirectMapSceneStreaming stream(
            mapWorld, [&](uint64_t, wp::DirectScenePayload& payload, std::string&) {
                payload.scene = unsupported;
                return true;
            });
        tour::CompiledMapTiles compiled{};
        compiled.world = 400;
        tour::CookedMapPlacement tile{};
        tile.mapNodeId = 10;
        tile.sceneAssetId = 9002;
        tile.worldTransform = glm::dmat4(1.0);
        compiled.tiles[{0, 0}] = {tile};
        tour::PakWriter writer;
        CHECK(tour::AddMapTiles(writer, compiled));
        auto bytes = writer.Finalize();
        std::string err;
        auto reader = tour::PakReader::Open(bytes, err);
        CHECK(reader && stream.BindMap(*reader, 400));
        if (reader) {
            wp::WorldPartition partition;
            partition.AddProvider(&stream.Provider());
            wp::StreamingInterest interest{};
            interest.world = 400;
            interest.position = glm::dvec3(128, 0, 128);
            interest.radiusMeters = 0;
            interest.layerMask = wp::StreamLayerBit(wp::StreamLayer::Scene);
            partition.SetInterests(&interest, 1);
            partition.UpdateFrame(1); // enqueue the tile read on the worker
            stream.WaitForWorkerIdle();
            partition.UpdateFrame(2); // fold: publication rejects the scene
            // The rejection text: World::InstantiateSceneHierarchy's
            // RESIDENT-RESOURCE validation fires first ("local mesh has
            // no resident World resource"); the registry's binding
            // phrasing ("... resource binding unresolved") is the same
            // contract one layer down. Assert the shared "resource"
            // substring so either validator's message satisfies the
            // contract (the BEHAVIOR - reject, no instance, no cluster,
            // tile inactive - is the pinned part).
            CHECK(stream.ActiveTileCount() == 0 && mapWorld.worldSceneInstances.Count() == 0 &&
                  stream.LastError().find("resource") != std::string::npos &&
                  mapWorld.pages.empty());
            partition.SetInterests(nullptr, 0);
            partition.UpdateFrame(3);
            partition.ClearProviders();
            CHECK(stream.UnbindMap());
        }
    }

    std::printf("world_scene_instance_tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
