// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Headless contracts for the GPUIR World -> GPU scene bridge.
#include <Engine/Renderer/gpu_scene_instancing.h>
#include <Engine/Renderer/gpu_scene_pages.h>
#include <Engine/Renderer/gpu_scene_raster.h>
#include <Engine/Renderer/gpu_scene_raster_geometry.h>
#include <Engine/Renderer/gpu_scene_raster_ownership.h>
#include <Engine/Renderer/gpu_scene_validation.h>
#include <Engine/Renderer/gpu_scene_world.h>
#include <Engine/Scene/scene.h>
#include <array>
#include <cstdio>
#include <span>
#include <vector>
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

int main() {
    // GPU-scene's full lit FS uses vertex RGBA as normalized weights for
    // two-to-four layer materials. Only opaque layered materials are admitted:
    // masked/transparent variants require consistent layered coverage in
    // depth, shadow, G-buffer and temporal passes first.
    {
        tour::Material material{};
        CHECK(OpaqueLayeredRasterEligible(material)); // plain opaque
        material.alphaMode = tour::AlphaMode::Mask;
        CHECK(OpaqueLayeredRasterEligible(material)); // plain MASK remains supported
        material.alphaMode = tour::AlphaMode::Blend;
        CHECK(OpaqueLayeredRasterEligible(material)); // plain BLEND unchanged
        material.values.layerMaterials.w = 2;
        CHECK(!OpaqueLayeredRasterEligible(material)); // layered BLEND
        material.alphaMode = tour::AlphaMode::Mask;
        CHECK(!OpaqueLayeredRasterEligible(material)); // layered MASK
        material.alphaMode = tour::AlphaMode::Opaque;
        CHECK(OpaqueLayeredRasterEligible(material));
        material.values.layerMaterials.w = 3;
        CHECK(OpaqueLayeredRasterEligible(material));
        material.values.layerMaterials.w = 4;
        CHECK(OpaqueLayeredRasterEligible(material));
        material.values.layerMaterials.w = 5;
        CHECK(!OpaqueLayeredRasterEligible(material)); // outside shader contract
        material.values.layerMaterials.w = 2;
        material.shadingModel = tour::ShadingModel::Masked;
        CHECK(!OpaqueLayeredRasterEligible(material)); // cutout even if alpha mode opaque
        material.shadingModel = tour::ShadingModel::DefaultLit;
        CHECK(OpaqueLayeredRasterEligible(material));
    }
    // Dither-enabled GPUScene instances must choose masked depth and
    // forward the independent location-8 fade flag to the lit shader.
    // Unflagged and already-masked instances retain their classifications.
    {
        constexpr uint32_t plain = 0u;
        constexpr uint32_t masked = InstanceFlagMasked;
        constexpr uint32_t faded = MakeInstanceFlags(plain, kDitherCloseupFlags);
        static_assert((faded & InstanceFlagMasked) != 0u);
        static_assert((faded & InstanceFlagDitherCloseup) != 0u);
        CHECK(MakeInstanceFlags(plain, 0u) == plain);
        CHECK(MakeInstanceFlags(masked, 0u) == masked);
        CHECK(MakeInstanceFlags(masked, kDitherCloseupFlags) ==
              (masked | InstanceFlagDitherCloseup));
        CHECK(MakeInstanceFlags(InstanceFlagDoubleSided, kDitherCloseupFlags) ==
              (InstanceFlagDoubleSided | faded));
    }
    // Page sizing is a pure CPU contract: no Vulkan device required.
    // BDA rows remain physically contiguous across page boundaries.
    {
        static_assert(TablePageLayout<Mesh>::RowsPerPage == 2048);
        static_assert(TablePageLayout<Lod>::RowsPerPage == 2048);
        static_assert(TablePageLayout<Submesh>::RowsPerPage == 2048);
        static_assert(TablePageLayout<Instance>::RowsPerPage == 455);
        static_assert(TablePageLayout<Leaf>::RowsPerPage == 819);
        static_assert(TablePageLayout<LeafMember>::RowsPerPage == 2048);
        size_t cap = 123, bytes = 123;
        CHECK(TablePageLayout<Instance>::Capacity(0, cap) && cap == 0);
        CHECK(TablePageLayout<Instance>::Bytes(0, bytes) && bytes == 0);
        CHECK(TablePageLayout<Instance>::Capacity(1, cap) && cap == 455);
        CHECK(TablePageLayout<Instance>::Bytes(1, bytes) && bytes == 65520);
        CHECK(TablePageLayout<Instance>::Capacity(455, cap) && cap == 455);
        CHECK(TablePageLayout<Instance>::Capacity(456, cap) && cap == 910);
        CHECK(TablePageLayout<Leaf>::Capacity(819, cap) && cap == 819);
        CHECK(TablePageLayout<Leaf>::Bytes(819, bytes) && bytes == 65520);
        CHECK(TablePageLayout<Leaf>::Capacity(820, cap) && cap == 1638);
        CHECK(TablePageLayout<LeafMember>::Capacity(2049, cap) && cap == 4096);
        CHECK(!TablePageLayout<Instance>::Capacity(SIZE_MAX, cap));
        CHECK(!TablePageLayout<Leaf>::Bytes(SIZE_MAX, bytes));
    }
    // Streamed-LOD admission must fail closed when a geometry-only
    // metadata update expands an AABB beyond the cached instance sphere.
    {
        const glm::vec4 sphere(0.0f, 0.0f, 0.0f, 2.0f);
        CHECK(RasterSphereContainsLodBounds(sphere, glm::vec3(-1.0f), glm::vec3(1.0f)));
        CHECK(!RasterSphereContainsLodBounds(sphere, glm::vec3(-2.0f), glm::vec3(2.0f)));
        CHECK(!RasterSphereContainsLodBounds(sphere, glm::vec3(2.0f), glm::vec3(3.0f)));
        CHECK(!RasterSphereContainsLodBounds(sphere, glm::vec3(1.0f), glm::vec3(-1.0f)));
        CHECK(!RasterSphereContainsLodBounds(
            glm::vec4(0.0f, 0.0f, 0.0f, -1.0f), glm::vec3(-1.0f), glm::vec3(1.0f)));
    }
    // Every compute invocation writes a verdict header, even when it
    // rejects an invalid leaf/member. Zero-filled readback is not a valid
    // visibility verdict; the slot is either unwritten or misaddressed.
    {
        InstanceCullVerdict empty{};
        empty.value = glm::uvec4(0u);
        CHECK(IsUnwrittenCullVerdict(empty));
        InstanceCullVerdict invalid{};
        invalid.value = glm::uvec4(InvalidIndex, 0u, 0u, 0u);
        CHECK(!IsUnwrittenCullVerdict(invalid));
        InstanceCullVerdict visible{};
        visible.value = glm::uvec4(0u, 1u, 1u, 0u);
        CHECK(!IsUnwrittenCullVerdict(visible));
        InstanceCullVerdict culled{};
        culled.value = glm::uvec4(0u, 1u, 0u, 0u);
        CHECK(!IsUnwrittenCullVerdict(culled));
    }
    // GPU-generated indexed draw commands must exactly match Vulkan's ABI.
    {
        const IndexedGeometry geo{231, 400, -12, 0};
        const RasterGroup group{4, 12345, 17, 0};
        const auto cmd = MakeRasterCommand(geo, group);
        CHECK(cmd.indexCount == 231 && cmd.firstIndex == 400 && cmd.vertexOffset == -12 &&
              cmd.instanceCount == 17 && cmd.firstInstance == 12345);
        const RasterGroup empty{4, 0, 0, 0};
        CHECK(MakeRasterCommand(geo, empty).instanceCount == 0);
    }
    // A Gfx mesh registration is only legal for one indexed command when
    // its cooked cluster index intervals are contiguous and in order.
    {
        std::vector<tour::Mesh> meshes;
        std::vector<tour::Cluster> clusters;
        meshes.emplace_back(tour::Mesh{0, 2});
        tour::Cluster first{};
        first.mesh = 0;
        first.indexOffset = 0;
        first.triCount = 2;
        tour::Cluster second{};
        second.mesh = 0;
        second.indexOffset = 6;
        second.triCount = 3;
        clusters.push_back(first);
        clusters.push_back(second);
        IndexedGeometryTables tables{};
        tables.meshes = meshes.data();
        tables.meshCount = uint32_t(meshes.size());
        tables.clusters = clusters.data();
        tables.clusterCount = uint32_t(clusters.size());
        tables.indexBase = 16; // absolute firstIndex = base + cluster offset
        IndexedGeometry indexed{};
        CHECK(ResolveIndexedGeometry(tables, 0, indexed));
        CHECK(indexed.indexCount == 15 && indexed.firstIndex == 16 && indexed.vertexOffset == 0);
        CHECK(!ResolveIndexedGeometry(tables, 1, indexed));
        clusters[1].indexOffset = 7; // not a contiguous index interval
        CHECK(!ResolveIndexedGeometry(tables, 0, indexed));
        CHECK(indexed.indexCount == 0);

        // Native registration-time physical ranges need no GfxFilter
        // cluster scan and become visible only after index upload.
        const std::array<tour::IndexedRange, 1> packed{{{0u, 15u}}};
        IndexedGeometryTables native{};
        native.meshCount = 1u;
        native.indexBase = 16u;
        native.nativeRanges = packed.data();
        native.nativeRangeCount = uint32_t(packed.size());
        native.nativeIndexWordCount = 15u;
        CHECK(!ResolveIndexedGeometry(native, 0u, indexed));
        native.nativeResident = true;
        CHECK(ResolveIndexedGeometry(native, 0u, indexed));
        CHECK(indexed.firstIndex == 16u && indexed.indexCount == 15u);
        native.nativeIndexWordCount = 14u; // streamed payload too short
        CHECK(!ResolveIndexedGeometry(native, 0u, indexed));
        native.nativeIndexWordCount = 15u;
        CHECK(ResolveIndexedGeometry(native, 0u, indexed));
        CHECK(!ResolveIndexedGeometry(native, 1u, indexed));
        CHECK(indexed.indexCount == 0u);
        native.indexBase = UINT32_MAX;
        CHECK(!ResolveIndexedGeometry(native, 0u, indexed));
        native.indexBase = 16u;
        native.nativeRangeCount = 0u;
        CHECK(!ResolveIndexedGeometry(native, 0u, indexed));
    }
    // Native indexed raster must agree with direct DrawIndexed on the
    // actual physical World surface, including its signed base vertex.
    {
        tour::StaticMesh mesh{};
        mesh.geometry.vertexCount = 32u;
        mesh.geometry.indexCount = 9u;
        mesh.geometry.surfaces.push_back(tour::Surface{40u, 9u, 64});
        tour::IndexedRange physical{};
        CHECK(ResolveWorldSurfaceIndexedRange(mesh, 0u, 128u, 128u, physical));
        CHECK(physical.firstIndex == 40u && physical.indexCount == 9u &&
              physical.vertexOffset == 64);
        IndexedGeometryTables source{};
        source.meshCount = 1u;
        source.nativeRanges = &physical;
        source.nativeRangeCount = 1u;
        source.nativeIndexWordCount = 128u;
        source.nativeResident = true;
        IndexedGeometry indexed{};
        CHECK(ResolveIndexedGeometry(source, 0u, indexed));
        CHECK(indexed.indexCount == 9u && indexed.firstIndex == 40u && indexed.vertexOffset == 64);
        CHECK(!ResolveWorldSurfaceIndexedRange(mesh, 0u, 48u, 128u, physical));
        CHECK(!ResolveWorldSurfaceIndexedRange(mesh, 0u, 128u, 90u, physical));
        mesh.geometry.surfaces.front().baseVertex = -1;
        CHECK(!ResolveWorldSurfaceIndexedRange(mesh, 0u, 128u, 128u, physical));
        mesh.geometry.surfaces.front().baseVertex = 64;
        mesh.geometry.surfaces.front().indexCount = 8u;
        CHECK(!ResolveWorldSurfaceIndexedRange(mesh, 0u, 128u, 128u, physical));
        mesh.geometry.surfaces.front().indexCount = 9u;
        // Out-of-range surface index fails closed.
        CHECK(!ResolveWorldSurfaceIndexedRange(mesh, 1u, 128u, 128u, physical));

        // Multi-surface: two primitive ranges resolve independently, and the
        // all-or-nothing helper returns the surface count only when every
        // range is representable.
        mesh.geometry.surfaces.push_back(tour::Surface{49u, 3u, 64});
        std::array<tour::IndexedRange, kMaxSubmeshesPerLod> ranges{};
        CHECK(ResolveWorldSurfaceIndexedRanges(mesh, 128u, 128u, ranges) == 2u);
        CHECK(ranges[0].firstIndex == 40u && ranges[0].indexCount == 9u);
        CHECK(ranges[1].firstIndex == 49u && ranges[1].indexCount == 3u &&
              ranges[1].vertexOffset == 64);
        // A malformed second surface makes the whole mesh unrepresentable.
        mesh.geometry.surfaces[1].indexCount = 4u; // not a multiple of 3
        CHECK(ResolveWorldSurfaceIndexedRanges(mesh, 128u, 128u, ranges) == 0u);
    }
    // Native indexed IDs reserve Gfx meshlet IDs when present but admit
    // World-only resident surfaces through a suffix. One conflicting Gfx
    // alias tombstones its descriptor instead of drawing wrong geometry.
    {
        std::vector<tour::IndexedRange> native(2);
        std::vector<uint8_t> conflicts(2, 0u);
        // `hasNativeSuffix` reports whether a World-only surface (no Gfx
        // meshlet id) was admitted to the suffix — the "native-only" tail the
        // frame submits alongside the task/mesh prepass. It is NOT the inverse
        // of task/mesh compatibility (a native-suffix id does NOT disable the
        // task/mesh path), so keep the polarity on the native-suffix fact.
        bool hasNativeSuffix = false;
        const tour::IndexedRange first{40u, 9u, 64};
        const tour::IndexedRange different{80u, 6u, 96};
        CHECK(RegisterNativeIndexedRange(native, conflicts, first, 0u, hasNativeSuffix) == 0u);
        CHECK(RegisterNativeIndexedRange(native, conflicts, first, 0u, hasNativeSuffix) == 0u);
        CHECK(!hasNativeSuffix);
        CHECK(RegisterNativeIndexedRange(native, conflicts, different, 0u, hasNativeSuffix) ==
              InvalidIndex);
        CHECK(native[0].indexCount == 0u && conflicts[0] != 0u);
        CHECK(RegisterNativeIndexedRange(native, conflicts, first, 0u, hasNativeSuffix) ==
              InvalidIndex);
        const uint32_t nativeOnly =
            RegisterNativeIndexedRange(native, conflicts, first, InvalidIndex, hasNativeSuffix);
        CHECK(nativeOnly == 2u && native.size() == 3u && hasNativeSuffix);
        CHECK(native[nativeOnly].vertexOffset == 64);
        CHECK(RegisterNativeIndexedRange(
                  native, conflicts, tour::IndexedRange{}, InvalidIndex, hasNativeSuffix) ==
              InvalidIndex);
        native.resize(kMaxRasterDrawGroups);
        CHECK(RegisterNativeIndexedRange(native, conflicts, first, InvalidIndex, hasNativeSuffix) ==
              InvalidIndex);
    }
    // Indexed geometry is keyed by persistent mesh slot + generation + LOD,
    // not by a transient filter mesh number. Re-registration must not
    // renumber the descriptor, and retirement must tombstone its draw range.
    {
        RenderDatabase db{};
        const auto sub = db.submeshes.Insert(Submesh{0u, InvalidIndex, InvalidIndex, 0u});
        const auto lod =
            db.lods.Insert(Lod{sub.slot, 1u, 0.0f, LodFlagResident | LodFlagFilterable});
        const auto mesh = db.meshes.Insert(Mesh{lod.slot, 1u, 1u, MeshFlagCompleteBounds});
        CHECK(bool(sub) && bool(lod) && bool(mesh));
        std::array<tour::Mesh, 2> gfxMeshes{tour::Mesh{0, 1}, tour::Mesh{1, 1}};
        std::array<tour::Cluster, 2> clusters{};
        clusters[0].mesh = 0;
        clusters[0].indexOffset = 0;
        clusters[0].triCount = 2;
        clusters[1].mesh = 1;
        clusters[1].indexOffset = 6;
        clusters[1].triCount = 2;
        IndexedGeometryTables tables{gfxMeshes.data(), 2u, clusters.data(), 2u, 20u};
        PersistentGeometryRegistry registry{};
        CHECK(registry.Synchronize(db, tables));
        const PersistentGeometryKey key{mesh.slot, mesh.generation, 0u};
        const uint32_t stable = registry.Find(key);
        CHECK(stable != InvalidIndex);
        CHECK(registry.FromTransient(0u) == stable);
        CHECK(registry.TransientAliases().size() == 2u);
        CHECK(registry.TransientAliases()[0] == stable);
        CHECK(registry.TransientAliases()[1] == InvalidIndex);
        CHECK(registry.Descriptors()[stable].firstIndex == 20u);
        const uint64_t originalRevision = registry.Revision();
        const uint64_t originalAliasRevision = registry.AliasRevision();
        CHECK(registry.Synchronize(db, tables));
        CHECK(registry.Revision() == originalRevision);
        CHECK(registry.AliasRevision() == originalAliasRevision); // no redundant uploads

        // Switching descriptor discovery to the native registration table
        // preserves persistent identity, alias slots and upload revisions.
        const std::array<tour::IndexedRange, 2> registered{{{0u, 6u}, {6u, 6u}}};
        IndexedGeometryTables nativeTables = tables;
        nativeTables.nativeRanges = registered.data();
        nativeTables.nativeRangeCount = uint32_t(registered.size());
        nativeTables.nativeIndexWordCount = 12u;
        nativeTables.nativeResident = true;
        CHECK(registry.Synchronize(db, nativeTables));
        CHECK(registry.Find(key) == stable);
        CHECK(registry.Revision() == originalRevision);
        CHECK(registry.AliasRevision() == originalAliasRevision);
        nativeTables.nativeResident = false;
        CHECK(!registry.Synchronize(db, nativeTables));
        CHECK(registry.Revision() == originalRevision);

        // GfxFilter re-registers this same logical LOD under a new
        // transient ID. The persistent key and descriptor slot survive.
        CHECK(db.submeshes.Update(sub, Submesh{1u, InvalidIndex, InvalidIndex, 0u}));
        CHECK(registry.Synchronize(db, tables));
        CHECK(registry.Find(key) == stable);
        CHECK(registry.FromTransient(1u) == stable);
        CHECK(registry.FromTransient(0u) == InvalidIndex);
        CHECK(registry.AliasRevision() > originalAliasRevision);
        CHECK(registry.TransientAliases()[1] == stable);
        CHECK(registry.Descriptors()[stable].firstIndex == 26u);

        // Physical eviction clears the GPU descriptor instead of leaving
        // stale index offsets accessible to the next indirect work build.
        CHECK(db.lods.Update(lod, Lod{sub.slot, 1u, 0.0f, 0u}));
        CHECK(registry.Synchronize(db, tables));
        CHECK(registry.Find(key) == stable);
        CHECK(registry.Descriptors()[stable].indexCount == 0u);
        CHECK(registry.FromTransient(1u) == InvalidIndex);

        // Re-residency reuses the same identity, but a retired mesh
        // generation must NEVER inherit that descriptor slot.
        CHECK(db.lods.Update(lod, Lod{sub.slot, 1u, 0.0f, LodFlagResident | LodFlagFilterable}));
        CHECK(registry.Synchronize(db, tables));
        CHECK(registry.Find(key) == stable);
        CHECK(registry.Descriptors()[stable].indexCount == 6u);
        CHECK(db.meshes.Erase(mesh));
        const auto recycled = db.meshes.Insert(Mesh{lod.slot, 1u, 1u, MeshFlagCompleteBounds});
        CHECK(recycled.slot == mesh.slot && recycled.generation != mesh.generation);
        CHECK(registry.Synchronize(db, tables));
        CHECK(registry.Descriptors()[stable].indexCount == 0u);
        const auto newer = registry.Find({recycled.slot, recycled.generation, 0u});
        CHECK(newer != InvalidIndex && newer != stable);
        CHECK(registry.Descriptors()[newer].indexCount == 6u);

        // A malformed published chain must fail closed without mutating
        // the last committed geometry descriptors.
        const auto beforeFailure = registry.Revision();
        CHECK(db.meshes.Update(recycled, Mesh{UINT32_MAX, 1u, 1u, 0u}));
        CHECK(!registry.Synchronize(db, tables));
        CHECK(registry.Revision() == beforeFailure);
        CHECK(registry.Descriptors()[newer].indexCount == 6u);

        // Flight-fenced slot recycling: once the tombstoned `stable` slot
        // ages past MaxFramesInFlight, a third generation reclaims it instead
        // of growing the descriptor array without bound.
        CHECK(db.meshes.Update(recycled, Mesh{lod.slot, 1u, 1u, MeshFlagCompleteBounds}));
        for (uint32_t f = 0; f < smvk::limits::MaxFramesInFlight; ++f)
            CHECK(registry.Synchronize(db, tables));
        CHECK(db.meshes.Erase(recycled));
        const auto third = db.meshes.Insert(Mesh{lod.slot, 1u, 1u, MeshFlagCompleteBounds});
        CHECK(registry.Synchronize(db, tables));
        const auto thirdId = registry.Find({third.slot, third.generation, 0u});
        CHECK(thirdId == stable);
        CHECK(registry.Descriptors().size() <= 2u);
    }
    // Multi-surface mesh: one LOD with N surfaces publishes N Submesh rows
    // (one geometryId per primitive range) and N descriptors keyed per
    // surface. All-or-nothing: a single unresolvable surface rejects the
    // whole instance back to the direct path instead of skipping a primitive.
    {
        RenderDatabase db{};
        SceneRegistry scene{};
        SourceRecord source{};
        source.instance = {9001u, 1u, 1u};
        source.mesh = {9001u, 2u, 1u};
        const auto stats = scene.Reconcile(std::span<const SourceRecord>(&source, 1), db);
        CHECK(stats.created == 1u && stats.meshesCreated == 1u);
        const auto meshId = scene.FindMesh(source.mesh);
        const auto instanceId = scene.Find(source.instance);
        CHECK(meshId && instanceId);

        // Publish a two-surface resident LOD.
        const LevelSource twoSurface{0.0f, {3u, 4u}, 2u, true, true};
        CHECK(scene.PublishMesh(source.mesh, std::span(&twoSurface, 1), true, db));
        const Mesh* mesh = db.meshes.Get(meshId);
        CHECK(mesh && mesh->lodCount == 1u && mesh->residentMask == 1u);
        const auto& lodRow = db.lods.Rows()[mesh->firstLod];
        CHECK(lodRow.identity.y == 1u && lodRow.value.submeshCount == 2u);
        CHECK((lodRow.value.flags & LodFlagFilterable) != 0u);
        const auto& sub0 = db.submeshes.Rows()[lodRow.value.firstSubmesh];
        const auto& sub1 = db.submeshes.Rows()[lodRow.value.firstSubmesh + 1u];
        CHECK(sub0.identity.y == 1u && sub0.value.geometryId == 3u);
        CHECK(sub1.identity.y == 1u && sub1.value.geometryId == 4u);
        CHECK(InstanceDrawReady(db, instanceId));
        CHECK(RasterIndexedInstanceReady(db, instanceId));

        // Native ranges for geometry IDs 3 and 4; both resolve through the
        // persistent registry into two distinct per-surface descriptors.
        const std::array<tour::IndexedRange, 5> ranges{{
            {0u, 0u, 0},
            {0u, 0u, 0},
            {0u, 0u, 0},
            {10u, 9u, 0},
            {20u, 6u, 0},
        }};
        IndexedGeometryTables tables{};
        tables.meshCount = uint32_t(ranges.size());
        tables.nativeRanges = ranges.data();
        tables.nativeRangeCount = uint32_t(ranges.size());
        tables.nativeIndexWordCount = 40u;
        tables.nativeResident = true;
        PersistentGeometryRegistry registry{};
        CHECK(registry.Synchronize(db, tables));
        const uint32_t d0 = registry.Find({meshId.slot, meshId.generation, 0u, 0u});
        const uint32_t d1 = registry.Find({meshId.slot, meshId.generation, 0u, 1u});
        CHECK(d0 != InvalidIndex && d1 != InvalidIndex && d0 != d1);
        CHECK(registry.FromTransient(3u) == d0);
        CHECK(registry.FromTransient(4u) == d1);
        CHECK(registry.Descriptors()[d0].firstIndex == 10u &&
              registry.Descriptors()[d0].indexCount == 9u);
        CHECK(registry.Descriptors()[d1].firstIndex == 20u &&
              registry.Descriptors()[d1].indexCount == 6u);

        // All-or-nothing: one surface without a registered geometry makes the
        // LOD non-filterable, so the whole instance stays on the direct path.
        const LevelSource oneMissing{0.0f, {3u, InvalidIndex}, 2u, true, true};
        CHECK(scene.PublishMesh(source.mesh, std::span(&oneMissing, 1), true, db));
        const auto& nonFilterable = db.lods.Rows()[mesh->firstLod];
        CHECK((nonFilterable.value.flags & LodFlagFilterable) == 0u);
        CHECK(!RasterIndexedInstanceReady(db, instanceId));
        CHECK(!InstanceDrawReady(db, instanceId));
    }
    // A streamed metadata update must not report success when its registered
    // DB submesh or LOD slot has been retired behind the bridge's back.
    // Otherwise an evicted LOD can retain a previously resident descriptor.
    {
        RenderDatabase db{};
        SceneRegistry registry{};
        SourceRecord source{};
        source.instance = {712u, 1u, 1u};
        source.mesh = {712u, 2u, 1u};
        const auto stats = registry.Reconcile(std::span<const SourceRecord>(&source, 1), db);
        CHECK(stats.created == 1u);
        const auto meshId = registry.FindMesh(source.mesh);
        // A provisional registration starts with no LOD rows. Publish one.
        const LevelSource resident{0.0f, {5u}, 1u, true, true};
        CHECK(registry.PublishMesh(source.mesh, std::span(&resident, 1), true, db));
        const auto* published = db.meshes.Get(meshId);
        CHECK(published && published->residentMask == 1u);
        const uint32_t firstLod = published ? published->firstLod : InvalidIndex;
        CHECK(firstLod < db.lods.Rows().size());
        const auto* lodRow = firstLod < db.lods.Rows().size() ? &db.lods.Rows()[firstLod] : nullptr;
        const uint32_t firstSub = lodRow ? lodRow->value.firstSubmesh : InvalidIndex;
        CHECK(firstSub < db.submeshes.Rows().size());
        // An invalidated DB row makes the in-place streamed update fail
        // closed, rather than silently accepting stale resident metadata.
        if (firstSub < db.submeshes.Rows().size()) {
            const auto generation = db.submeshes.Rows()[firstSub].identity.x;
            CHECK(db.submeshes.Erase({firstSub, generation}));
            const LevelSource evicted{0.0f, {InvalidIndex}, 1u, false, true};
            CHECK(!registry.PublishMesh(source.mesh, std::span(&evicted, 1), true, db));
        }
    }
    // Geometry-only revisions must not revisit CPU drawItems or reconcile
    // the complete instance registry. The empty World tests the control
    // path without requiring Vulkan or a cooked cluster.
    {
        tour::World world{};
        RenderDatabase snapshot{};
        WorldSynchronizer sync{};
        const auto first = sync.Synchronize(world, snapshot, 1);
        CHECK(first.topologyReconciled && first.geometryRefreshed);
        CHECK(!sync.SourceForNode(0).registration);
        CHECK(sync.SourceForNode(UINT32_MAX).slot == InvalidIndex);

        const auto unchanged = sync.Synchronize(world, snapshot, 1);
        CHECK(!unchanged.topologyReconciled && !unchanged.geometryRefreshed);
        const auto geometryOnly = sync.Synchronize(world, snapshot, 2);
        CHECK(!geometryOnly.topologyReconciled && geometryOnly.geometryRefreshed);
        CHECK(geometryOnly.created == 0 && geometryOnly.updated == 0 && geometryOnly.retired == 0 &&
              geometryOnly.geometryMeshesVisited == 0);
        ++world.gpuSceneTopologyRevision;
        const auto topology = sync.Synchronize(world, snapshot, 2);
        CHECK(topology.topologyReconciled);
    }
    // Gameplay-owned nodes are not in pageMergedNodes, but must be
    // reconciled into GPU Scene using stable World-owned identities.
    // The fixture uses the resolved World mesh row directly; gameplay's
    // AssetManager-backed SetMesh path writes the same Scene mesh row.
    {
        tour::World world{};
        auto owned = std::make_unique<tour::WorldPage>(nullptr);
        owned->SetOfflineMode(true);
        const int authored = addNode(owned->m_hierarchy, -1, 0);
        const auto mesh = owned->staticMeshes.create(tour::StaticMesh{});
        CHECK(SetMesh(owned->m_hierarchy, uint32_t(authored), mesh.index()));
        world.RegisterPage(std::move(owned));
        world.ResolveAndFixup_pages();
        CHECK(!world.meshLocations.empty());
        const uint32_t worldMesh = 0;
        const ::tour::NodeHandle first = world.AddNode();
        const ::tour::NodeHandle second = world.AddNode();
        CHECK(world.IsGameNode(first) && world.IsGameNode(second));
        CHECK(SetMesh(world.m_hierarchy, ::tour::NodeHandleSlot(first), worldMesh));
        CHECK(SetMesh(world.m_hierarchy, ::tour::NodeHandleSlot(second), worldMesh));
        world.RefreshRuntimeSceneCaches();
        RenderDatabase snapshot{};
        WorldSynchronizer sync{};
        const auto spawned = sync.Synchronize(world, snapshot);
        CHECK(spawned.created == 3 && spawned.meshesCreated == 1);
        const SourceKey key1 = sync.SourceForNode(::tour::NodeHandleSlot(first));
        const SourceKey key2 = sync.SourceForNode(::tour::NodeHandleSlot(second));
        const SourceKey authoredKey = sync.SourceForNode(uint32_t(authored));
        CHECK(key1.registration != 0 && key1.registration != authoredKey.registration);
        CHECK(key1.registration == key2.registration && key1.slot != key2.slot);
        CHECK(key1.generation ==
              ::tour::NodeGenerationOf(world.m_hierarchy, ::tour::NodeHandleSlot(first)));
        CHECK(sync.Find(key1) && sync.Find(key2));
        const auto steady = sync.Synchronize(world, snapshot);
        CHECK(!steady.topologyReconciled && steady.created == 0);
        // A shared block crosses spatial cells without reallocating its
        // instances or republishing its member range on any flight.
        const uint32_t a = tour::NodeHandleSlot(first), b = tour::NodeHandleSlot(second);
        const InstanceBlocks blocks{{a, b}};
        const auto bound = sync.Synchronize(world, snapshot, 0, {}, blocks);
        CHECK(bound.topologyReconciled && bound.leafPublicationOk);
        const auto idA = sync.Find(key1), idB = sync.Find(key2);
        const auto leaf = sync.LeafForInstance(idA);
        CHECK(leaf && sync.LeafForInstance(idB) == leaf);
        CHECK(sync.LeafForInstance(sync.Find(authoredKey)) != leaf);
        const auto range = snapshot.leaves.Get(leaf)->range;
        CHECK(range.y == 2);
        const auto discard = [](size_t, const void*, size_t) { return true; };
        CHECK(snapshot.leafMembers.Publish(0, true, discard));
        CHECK(snapshot.instances.Publish(0, true, discard));
        for (auto node : {a, b}) {
            world.m_hierarchy.localTransform[node][3].x = 384.0f;
            tour::markAsChanged(world.m_hierarchy, int(node));
        }
        tour::recalculateGlobalTransforms(world.m_hierarchy);
        const auto moved = sync.Synchronize(world, snapshot, 0, {}, blocks);
        CHECK(moved.updated == 2 && !moved.topologyReconciled && moved.leafPublicationOk);
        CHECK(sync.Find(key1) == idA && sync.Find(key2) == idB);
        CHECK(sync.LeafForInstance(idA) == leaf && snapshot.leaves.Get(leaf)->range == range);
        CHECK(snapshot.leafMembers.PendingRows(0) == 0 && snapshot.instances.PendingRows(0) == 2);
        CHECK(tour::JoinDoubleFloat(snapshot.instances.Get(idA)->worldPosition).x == 384.0);
        CHECK(sync.Synchronize(world, snapshot, 0, {}, blocks).updated == 0);
        sync.InvalidateBlockLayout();
        CHECK(sync.Synchronize(world, snapshot, 0, {}, InstanceBlocks{{a}, {b}}).leafPublicationOk);
        CHECK(sync.LeafForInstance(idA) != sync.LeafForInstance(idB));
        CHECK(sync.Synchronize(world, snapshot).topologyReconciled);
        CHECK(sync.LeafForInstance(idA) == sync.LeafForInstance(idB));
        // Streaming can temporarily present an invalid LOD chain after
        // an asset reload. Do not accept an old resident mask or consume
        // this geometry revision; retry once metadata is repaired.
        auto savedChains = std::move(world.lodChains);
        const auto rejected = sync.Synchronize(world, snapshot, 1u);
        CHECK(rejected.geometryRefreshed && !rejected.leafPublicationOk);
        world.lodChains = std::move(savedChains);
        const auto recovered = sync.Synchronize(world, snapshot, 1u);
        CHECK(recovered.geometryRefreshed && recovered.leafPublicationOk);
        const auto stable = sync.Synchronize(world, snapshot, 1u);
        CHECK(!stable.geometryRefreshed && stable.leafPublicationOk);
        CHECK(world.RemoveNode(first));
        const auto removed = sync.Synchronize(world, snapshot);
        CHECK(removed.retired == 1 && removed.meshesRetired == 0);
        CHECK(!sync.Find(key1) && sync.Find(key2));
        const ::tour::NodeHandle replacement = world.AddNode();
        CHECK(world.IsGameNode(replacement));
        CHECK(SetMesh(world.m_hierarchy, ::tour::NodeHandleSlot(replacement), worldMesh));
        world.RefreshRuntimeSceneCaches();
        const auto respawned = sync.Synchronize(world, snapshot);
        const SourceKey replacementKey = sync.SourceForNode(::tour::NodeHandleSlot(replacement));
        CHECK(respawned.created == 1 && respawned.meshesCreated == 0);
        CHECK(replacementKey != key1 && replacementKey.registration == key2.registration);
        CHECK(sync.Find(replacementKey) && !sync.Find(key1));
    }
    // Temporal GPU-scene seed is keyed by persistent slot + generation,
    // not by work slot, draw order or last frame's geometry ID.
    {
        std::array<uint32_t, 5> previous{{0u, 10u, 22u, 0u, 31u}};
        CHECK(RasterTemporalSeedMember(previous, {1u, 10u}));
        CHECK(RasterTemporalSeedMember(previous, {2u, 22u}));
        CHECK(!RasterTemporalSeedMember(previous, {2u, 23u}));
        CHECK(!RasterTemporalSeedMember(previous, {0u, 0u}));
        CHECK(!RasterTemporalSeedMember(previous, {3u, 1u}));
        CHECK(!RasterTemporalSeedMember(previous, {5u, 31u}));
        CHECK(!RasterTemporalSeedMember(previous, {UINT32_MAX, 31u}));
        // Work reordering may change indirect firstInstance, but never
        // the identity used for seed/remainder membership.
        std::array<InstanceReference, 3> ordered{{{2u, 22u}, {1u, 10u}, {4u, 31u}}};
        std::array<InstanceReference, 3> shuffled{{ordered[2], ordered[0], ordered[1]}};
        for (const auto& id : shuffled)
            CHECK(RasterTemporalSeedMember(previous, id));
        // No previous frame: bootstrap with a full remainder, no seed.
        CHECK(!RasterTemporalSeedMember({}, {1u, 10u}));
    }
    // Canonical static-source ownership, independent of drawItems sort order.
    // Admission never commits ownership until the GPU work is prepared.
    {
        RasterOwnershipEntry entries[] = {
            {{22, 5, 1}, false},
            {{11, 2, 1}, true},
            {{11, 8, 1}, true},
        };
        CanonicalRasterOwnership owners;
        CHECK(owners.Publish(entries));
        CHECK(owners.Valid() && owners.Size() == 3);
        CHECK(owners.OwnsLegacy({11, 2, 1}));
        owners.CommitGpuPrepared();
        CHECK(owners.OwnsGpu({11, 2, 1}));
        CHECK(owners.OwnsGpu({11, 8, 1}));
        CHECK(owners.OwnsLegacy({22, 5, 1}));
        // The GPU mask is indexed by *persistent instance slot*, not
        // draw-order. Only compatible rows carry their exact generation.
        std::array<uint32_t, 9> mask{};
        const auto find = [](SourceKey key) -> Handle<Instance> {
            if (key == SourceKey{11, 2, 1})
                return {7, 19};
            if (key == SourceKey{11, 8, 1})
                return {2, 31};
            if (key == SourceKey{22, 5, 1})
                return {4, 9};
            return {};
        };
        CHECK(owners.BuildGenerationMask(mask, find));
        CHECK(mask[7] == 19 && mask[2] == 31);
        CHECK(mask[4] == 0 && mask[0] == 0);
        mask[7] = 100;
        CHECK(owners.BuildGenerationMask(mask, find) && mask[7] == 19);
        CHECK(!owners.BuildGenerationMask(std::span<uint32_t>(mask.data(), 3), find));
        CHECK(std::all_of(
            mask.begin(), mask.begin() + 3, [](uint32_t generation) { return generation == 0; }));
        // The caller must refuse publication after a failed build.

        CHECK(owners.OwnsLegacy({11, 2, 2})); // generation changed
        CHECK(owners.OwnsLegacy({99, 2, 1})); // unknown registration
        owners.BeginFrame();                  // publication / pipeline failed on next flight
        CHECK(!owners.GpuActive() && owners.OwnsLegacy({11, 2, 1}));
        owners.CommitGpuPrepared();
        CHECK(owners.OwnsGpu({11, 2, 1}));
        // A dirty topology publication takes ownership back immediately.
        RasterOwnershipEntry next[] = {
            {{11, 2, 2}, true},
            {{22, 5, 1}, false},
        };
        CHECK(owners.Publish(next));
        CHECK(owners.OwnsLegacy({11, 2, 2})); // until next GPU commit
        owners.CommitGpuPrepared();
        CHECK(owners.OwnsGpu({11, 2, 2}));
        CHECK(owners.OwnsLegacy({11, 2, 1}));
        CHECK(owners.OwnsLegacy({22, 5, 1}));
        RasterOwnershipEntry duplicates[] = {
            {{33, 1, 1}, true},
            {{33, 1, 1}, false},
        };
        CHECK(!owners.Publish(duplicates));
        owners.CommitGpuPrepared();
        CHECK(!owners.GpuActive() && owners.OwnsLegacy({33, 1, 1}));
        CHECK(!owners.BuildGenerationMask(mask, find));
        CHECK(std::all_of(
            mask.begin(), mask.end(), [](uint32_t generation) { return generation == 0; }));
        RasterOwnershipEntry invalid[] = {{{0, 1, 1}, true}};
        CHECK(!owners.Publish(invalid));
        CHECK(owners.OwnsLegacy({0, 1, 1}));
        owners.Reset();
        CHECK(!owners.Valid() && owners.Size() == 0);
    }
    RenderDatabase db{};
    SceneRegistry bridge{};
    SourceRecord a{};
    a.instance = {100, 4, 1};
    a.mesh = {100, 11, 1};
    a.material = 6;
    a.userData = 0xABCD1234u;
    SourceRecord b = a;
    b.instance = {200, 7, 2};

    std::vector<SourceRecord> list{a, b};
    auto stats = bridge.Reconcile(list, db);
    CHECK(stats.created == 2 && stats.meshesCreated == 1);
    CHECK(db.instances.LiveCount() == 2 && db.meshes.LiveCount() == 1);
    const auto ida = bridge.Find(a.instance), idb = bridge.Find(b.instance);
    CHECK(ida && idb && ida != idb);
    // Resolved material-instance userData is baked into the Instance row and
    // forwarded to the lit FS location-9 input (ProjectLit hooks).
    CHECK(db.instances.Get(ida)->userData == 0xABCD1234u);
    CHECK(db.instances.Get(idb)->userData == 0xABCD1234u);

    // Material sort order and merged node enumeration are NOT identity.
    std::swap(list[0], list[1]);
    stats = bridge.Reconcile(list, db);
    CHECK(stats.created == 0 && stats.retired == 0 && stats.updated == 0);
    CHECK(bridge.Find(a.instance) == ida && bridge.Find(b.instance) == idb);

    // Only changed global transform creates an upload. The change is
    // coalesced with the original insert until the flight is published.
    glm::mat4 moved(1.0f);
    moved[3] = glm::vec4(42.0f, 3.0f, -12.0f, 1.0f);
    CHECK(bridge.UpdateGlobal(a.instance, moved, db));
    CHECK(!bridge.UpdateGlobal(a.instance, moved, db));
    CHECK(db.instances.Get(ida)->worldPosition.high.x == 42.0f);
    CHECK(db.instances.PendingRows(0) == 2);
    CHECK(db.instances.Publish(0, true, [](size_t, const void*, size_t) { return true; }));
    CHECK(db.instances.PendingRows(0) == 0);
    CHECK(!bridge.UpdateGlobal(a.instance, moved, db));
    CHECK(db.instances.PendingRows(0) == 0);

    // Unload a single object: the shared mesh remains for survivor.
    stats = bridge.Reconcile(std::span<const SourceRecord>(&b, 1), db);
    CHECK(stats.retired == 1 && stats.meshesRetired == 0);
    CHECK(!db.instances.Contains(ida) && db.instances.Contains(idb));

    // A new incarnation cannot alias the old GPU handle, even if its
    // cluster-local slot and (12-bit) node generation look identical.
    SourceRecord reloaded = a;
    reloaded.instance.registration = 300;
    std::vector<SourceRecord> next{b, reloaded};
    stats = bridge.Reconcile(next, db);
    CHECK(stats.created == 1);
    auto fresh = bridge.Find(reloaded.instance);
    CHECK(fresh && fresh != ida && !db.instances.Contains(ida));

    // A new mesh incarnation is separately allocated and the last
    // reference to an old mesh causes its tombstone to be published.
    reloaded.mesh.registration = 300;
    stats = bridge.Reconcile(std::span<const SourceRecord>(&reloaded, 1), db);
    CHECK(stats.meshesCreated == 1 && stats.meshesRetired == 1);
    CHECK(db.meshes.LiveCount() == 1);

    // Provisional mesh registrations must never be treated as draw ready.
    const auto current = bridge.Find(reloaded.instance);
    const auto meshKey = bridge.FindMesh(reloaded.mesh);
    CHECK(!InstanceDrawReady(db, current));
    CHECK(!RasterIndexedInstanceReady(db, current));
    const LevelSource missingBounds{0.0f, {7u}, 1u, true, false};
    CHECK(bridge.PublishMesh(reloaded.mesh, std::span(&missingBounds, 1), false, db));
    CHECK(!InstanceDrawReady(db, current));
    CHECK(RasterIndexedInstanceReady(db, current)); // bounds conservatively bypassed
    const LevelSource readyLevel{0.0f, {7u}, 1u, true, true};
    CHECK(bridge.PublishMesh(reloaded.mesh, std::span(&readyLevel, 1), true, db));
    CHECK(InstanceDrawReady(db, current));
    CHECK(RasterIndexedInstanceReady(db, current));

    // Multi-LOD raster admission: the GPU selector chooses the finest
    // registered resident sibling. The source's conservative bounds must
    // cover ALL cooked levels, including nonresident ones.
    const std::array<LevelSource, 3> levels{{
        {0.0f, {7u}, 1u, true, true},
        {1.0f, {8u}, 1u, true, true},
        {2.0f, {InvalidIndex}, 1u, false, true},
    }};
    CHECK(bridge.PublishMesh(reloaded.mesh, levels, true, db));
    CHECK(RasterIndexedInstanceReady(db, current));
    // LOD0 eviction is allowed: the GPU selector falls back to LOD1.
    auto fallbackLevels = levels;
    fallbackLevels[0] = {0.0f, {InvalidIndex}, 1u, false, true};
    CHECK(bridge.PublishMesh(reloaded.mesh, fallbackLevels, true, db));
    CHECK(RasterIndexedInstanceReady(db, current));
    // Unknown bounds invalidate the union sphere: never GPU-own a
    // multi-LOD mesh while any sibling can escape the published bounds.
    auto unknownBounds = levels;
    unknownBounds[2] = {2.0f, {InvalidIndex}, 1u, false, false};
    CHECK(bridge.PublishMesh(reloaded.mesh, unknownBounds, false, db));
    CHECK(!RasterIndexedInstanceReady(db, current));
    // A resident level with no registered filterable geometry is not
    // safe to draw, even when another LOD is usable.
    auto missingGeometry = levels;
    missingGeometry[1] = {1.0f, {InvalidIndex}, 1u, true, true};
    CHECK(bridge.PublishMesh(reloaded.mesh, missingGeometry, true, db));
    CHECK(!RasterIndexedInstanceReady(db, current));
    // No resident geometry must never result in GPU ownership.
    auto noResidency = levels;
    noResidency[0].resident = false;
    noResidency[1].resident = false;
    CHECK(bridge.PublishMesh(reloaded.mesh, noResidency, true, db));
    CHECK(!RasterIndexedInstanceReady(db, current));
    // Restore the original single-LOD fixture for generation checks.
    CHECK(bridge.PublishMesh(reloaded.mesh, std::span(&readyLevel, 1), true, db));
    CHECK(RasterIndexedInstanceReady(db, current));

    auto corrupted = *db.instances.Get(current);
    corrupted.refs.y += 1; // stale mesh generation
    CHECK(db.instances.Update(current, corrupted));
    CHECK(!InstanceDrawReady(db, current));
    CHECK(!RasterIndexedInstanceReady(db, current));
    corrupted.refs.y = meshKey.generation;
    CHECK(db.instances.Update(current, corrupted));
    CHECK(InstanceDrawReady(db, current));
    const LevelSource evicted{0.0f, {InvalidIndex}, 1u, false, true};
    CHECK(bridge.PublishMesh(reloaded.mesh, std::span(&evicted, 1), true, db));
    CHECK(!InstanceDrawReady(db, current));
    CHECK(!RasterIndexedInstanceReady(db, current));

    bridge.Clear(db);
    CHECK(db.instances.LiveCount() == 0 && db.meshes.LiveCount() == 0);

    // Double-authored transforms must reach the GPU scene without first
    // collapsing into float32 absolute-world matrix translation.
    RenderDatabase largeDb{};
    SceneRegistry largeBridge{};
    SourceRecord large{};
    large.instance = {900, 1, 1};
    large.mesh = {900, 2, 1};
    large.globalModel = glm::dmat4(1.0);
    const glm::dvec3 largeOrigin(1.0e12, -1.0e12, 1.0e12);
    large.globalModel[3] = glm::dvec4(largeOrigin + glm::dvec3(0.25, -0.125, 0.5), 1.0);
    const auto added = largeBridge.Reconcile(std::span<const SourceRecord>(&large, 1), largeDb);
    CHECK(added.created == 1);
    const auto largeId = largeBridge.Find(large.instance);
    CHECK(largeId);
    const auto worldPosition = tour::JoinDoubleFloat(largeDb.instances.Get(largeId)->worldPosition);
    CHECK(glm::length(worldPosition - glm::dvec3(large.globalModel[3])) < 0.01);
    glm::dmat4 movedDouble = large.globalModel;
    movedDouble[3].x += 0.125;
    CHECK(largeBridge.UpdateGlobal(large.instance, movedDouble, largeDb));
    const auto movedPosition = tour::JoinDoubleFloat(largeDb.instances.Get(largeId)->worldPosition);
    CHECK(std::abs(movedPosition.x - (largeOrigin.x + 0.375)) < 0.01);
    CHECK(!largeBridge.UpdateGlobal(large.instance, movedDouble, largeDb));

    // The instancing planner uses ONLY GPU-scene generational identities;
    // selected LOD, material, and flags remain distinct draw keys.
    RenderDatabase planDb{};
    SceneRegistry planRegistry{};
    SourceRecord i0{};
    i0.instance = {1001, 1, 1};
    i0.mesh = {1001, 5, 1};
    i0.material = 11;
    SourceRecord i1 = i0;
    i1.instance = {1001, 2, 1};
    SourceRecord i2 = i0;
    i2.instance = {1001, 3, 1};
    i2.material = 12;
    std::vector<SourceRecord> instanceSources{i0, i1, i2};
    const auto planSync = planRegistry.Reconcile(instanceSources, planDb);
    CHECK(planSync.created == 3);
    const auto h0 = planRegistry.Find(i0.instance);
    const auto h1 = planRegistry.Find(i1.instance);
    const auto h2 = planRegistry.Find(i2.instance);
    const LevelSource twoLods[2] = {{0.0f, {31u}, 1u, true, true}, {0.5f, {32u}, 1u, true, true}};
    CHECK(planRegistry.PublishMesh(i0.mesh, std::span(twoLods), true, planDb));
    const InstanceDrawCandidate chosen[] = {{h1, 0u},
                                            {h2, 0u},
                                            {h0, 0u},
                                            {h0, 1u},
                                            {Handle<Instance>{h0.slot, h0.generation + 1u}, 0u},
                                            {h1, 9u}};
    const auto plan = BuildInstanceDrawPlan(planDb, chosen);
    CHECK(plan.rejected == 2u);
    CHECK(plan.refs.size() == 4u && plan.ranges.size() == 3u);
    CHECK(plan.ranges[0].instanceCount == 2u);
    CHECK(plan.ranges[0].firstInstance == 0u);
    CHECK(plan.ranges[0].key.lod == 0u && plan.ranges[0].key.material == 11u);
    CHECK(plan.refs[0] == h1 && plan.refs[1] == h0);
    CHECK(plan.ranges[1].instanceCount == 1u && plan.ranges[1].key.material == 12u);
    CHECK(plan.ranges[2].instanceCount == 1u && plan.ranges[2].key.lod == 1u);
    // Eviction and stale generations are rejected; the direct fallback
    // continues to own anything that is not ready for GPU-scene raster.
    const LevelSource oneEvicted[2] = {{0.0f, {31u}, 1u, true, true},
                                       {0.5f, {InvalidIndex}, 1u, false, true}};
    CHECK(planRegistry.PublishMesh(i0.mesh, std::span(oneEvicted), true, planDb));
    const auto evictedPlan = BuildInstanceDrawPlan(planDb, chosen);
    CHECK(evictedPlan.rejected == 3u);
    CHECK(evictedPlan.refs.size() == 3u);
    planRegistry.Clear(planDb);
    const auto retiredPlan = BuildInstanceDrawPlan(planDb, chosen);
    CHECK(retiredPlan.refs.empty() && retiredPlan.rejected == 6u);

    // Recalculation clears the existing dirty-at-level queues, but the
    // GPU scene journal keeps the successfully recomputed parent + child.
    ::tour::TransformHierarchy scene{};
    int parent = addNode(scene, -1, 0);
    int child = addNode(scene, parent, 1);
    scene.localTransform[parent][3] = glm::vec4(1, 2, 3, 1);
    ::tour::markAsChanged(scene, parent);
    CHECK(::tour::recalculateGlobalTransforms(scene));
    bool sawParent = false, sawChild = false;
    for (::tour::NodeId n : scene.gpuSceneGlobalChanges) {
        if (n == uint32_t(parent))
            sawParent = true;
        if (n == uint32_t(child))
            sawChild = true;
    }
    CHECK(sawParent && sawChild);
    const size_t pendingBefore = scene.gpuSceneGlobalChanges.size();
    ::tour::markAsChanged(scene, parent);
    CHECK(::tour::recalculateGlobalTransforms(scene));
    CHECK(scene.gpuSceneGlobalChanges.size() == pendingBefore);
    // Mutable material access is conservatively journaled; duplicate
    // marks coalesce and the renderer consumes the list only once.
    tour::World dirtyWorld;
    dirtyWorld.materialLocations.resize(3);
    dirtyWorld.MarkMaterialDirty(2);
    dirtyWorld.MarkMaterialDirty(2);
    dirtyWorld.MarkMaterialDirty(0);
    auto dirty = dirtyWorld.TakeMaterialDirtySlots();
    CHECK(dirty.size() == 2 && dirty[0] == 2u && dirty[1] == 0u);
    CHECK(dirtyWorld.TakeMaterialDirtySlots().empty());
    dirtyWorld.MarkMaterialDirty(1);
    dirty = dirtyWorld.TakeMaterialDirtySlots();
    CHECK(dirty.size() == 1 && dirty[0] == 1u);
    dirtyWorld.MarkMaterialDirty(400);
    CHECK(dirtyWorld.TakeMaterialDirtySlots().empty());

    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
