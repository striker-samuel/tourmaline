// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Included once by WorldRenderer.cpp. No access to placement tiles or
// height fields here. These are final positions, indices and ranges.
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Renderer/geometry_upload.h>
#include <Engine/Renderer/ray_ground_asset.h>
#include <Engine/Renderer/vertex_pack.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <cfloat>

namespace tour::ray_hulls {
inline uint32_t MaterialForMesh(const World& world, const std::string& uri) {
    if (uri.empty())
        return UINT32_MAX;
    const auto mesh = world.ResolveMeshAcrossClusters(uri);
    if (!mesh)
        return UINT32_MAX;
    for (const auto& item : world.drawItems) {
        if (item.mesh >= world.meshLocations.size())
            continue;
        const auto& loc = world.meshLocations[item.mesh];
        if (loc.cluster == mesh->cluster && loc.handle == mesh->handle)
            return item.material;
    }
    return UINT32_MAX;
}

inline bool Upload(std::span<const uint8_t> positions,
                   std::span<const uint8_t> indices,
                   std::span<const Range> ranges,
                   smvk::ResourceManager& ctx,
                   smvk::StaticMeshAllocation& allocation,
                   std::vector<smvk::RayTracingInstance>& output) {
    if (indices.empty())
        return true;
    output.reserve(ranges.size());
    static_assert(sizeof(Point) == sizeof(PackedVertexPosition));
    smvk::StaticGeometrySource src{};
    src.vertexCount = uint32_t(positions.size() / sizeof(Point));
    src.indexCount = uint32_t(indices.size() / sizeof(uint32_t));
    src.shadeSrc = sizeof(Point) * src.vertexCount;
    src.idxSrc = src.shadeSrc + sizeof(PackedVertexShading) * src.vertexCount;
    src.aabbMin = glm::vec3(FLT_MAX);
    src.aabbMax = -src.aabbMin;
    for (size_t i = 0; i < src.vertexCount; ++i) {
        Point p;
        std::memcpy(&p, positions.data() + i * sizeof(p), sizeof(p));
        src.aabbMin = glm::min(src.aabbMin, glm::vec3(p.x, p.y, p.z));
        src.aabbMax = glm::max(src.aabbMax, glm::vec3(p.x, p.y, p.z));
    }
    // RT reads positions only. Zero the unused shading stream required by
    // the common static geometry service, and stage all ranges atomically.
    // A dense bake can exceed the remaining frame scratch on large worlds.
    std::vector<uint8_t> blob(src.idxSrc + sizeof(uint32_t) * src.indexCount);
    std::memcpy(blob.data(), positions.data(), positions.size());
    std::memcpy(blob.data() + src.idxSrc, indices.data(), indices.size());
    auto uploaded = smvk::UploadStaticGeometry(ctx, blob.data(), std::span(&src, 1));
    if (uploaded.empty())
        return false;
    ctx.FlushUploads();
    ctx.WaitForUploads();
    allocation = uploaded.front().alloc;
    const auto& surface = uploaded.front().mesh.geometry.surfaces.front();
    uint32_t first = surface.firstIndex;
    for (const auto& range : ranges) {
        smvk::RayTracingInstance inst{};
        inst.firstIndex = first;
        inst.baseVertex = surface.baseVertex;
        inst.vertexCount = src.vertexCount;
        inst.transform[0] = inst.transform[5] = inst.transform[10] = 1.f;
        inst.indexCount = range.count;
        first += range.count;
        output.push_back(inst);
    }
    return true;
}
} // namespace tour::ray_hulls

bool tour::WorldRenderer::InstallPlacementHulls(std::span<const uint8_t> bytes) {
    ray_hulls::Asset asset;
    if (!m_context || !m_world || !ray_hulls::Decode(bytes, asset))
        return false;
    std::vector<std::string> uris;
    std::vector<uint32_t> materials;
    uint32_t lower = 0;
    for (auto& range : asset.ranges) {
        lower += !range.upper;
        materials.push_back(ray_hulls::MaterialForMesh(*m_world, range.uri));
        uris.push_back(std::move(range.uri));
    }
    smvk::StaticMeshAllocation allocation{};
    std::vector<smvk::RayTracingInstance> instances;
    const std::span<const uint8_t> positions{
        reinterpret_cast<const uint8_t*>(asset.vertices.data()),
        asset.vertices.size() * sizeof(ray_hulls::Point)};
    const std::span<const uint8_t> indices{reinterpret_cast<const uint8_t*>(asset.indices.data()),
                                           asset.indices.size() * sizeof(uint32_t)};
    if (!ray_hulls::Upload(positions, indices, asset.ranges, *m_context, allocation, instances))
        return false;
    const auto old = m_hullAllocation;
    m_hullAllocation = allocation;
    m_hullInstances.swap(instances);
    m_hullMaterials.swap(materials);
    m_hullUris.swap(uris);
    m_hullSceneTopology = m_world->gpuSceneTopologyRevision;
    m_hullMaterialTopology = m_world->materialTopologyRevision;
    m_hullLowerCount = lower;
    m_hullStats = asset.stats;
    m_hullPlan = asset.plan;
    m_hullsFailed = false;
    ++m_hullGeneration;
    if (old.vertexAllocation)
        smvk::DeferFreeStaticMeshRanges(m_context, old.vertexAllocation, old.indexAllocation, 0);
    std::fprintf(
        stderr,
        "[RayHulls] installed generation=%llu bytes=%zu tiles=%u triangles=%u ranges=%zu\n",
        static_cast<unsigned long long>(m_hullGeneration),
        bytes.size(),
        m_hullStats.tiles,
        m_hullStats.triangles,
        m_hullInstances.size());
    return true;
}

bool tour::WorldRenderer::InstallRayGround(std::shared_ptr<const ray_hulls::GroundPage> page) {
    if (!page || !m_context || !m_world || !m_world->terrainSource.hasTerrain)
        return false;
    const auto& mesh = page->mesh();
    const auto& meta = m_world->terrainSource.hfield.meta;
    if (mesh.header.quads !=
        std::min(smvk::terrain::BlocksPerAxis(meta) * smvk::terrain::kBlockLods[2],
                 ray_hulls::GroundHeader::Limit))
        return false;
    std::array<unsigned, 3> slots{};
    std::array<ray_hulls::Range, 3> ranges{};
    size_t groups = 0;
    for (unsigned i = 0; i < mesh.header.counts.size(); ++i) {
        if (mesh.header.counts[i]) {
            slots[groups] = i;
            ranges[groups++].count = mesh.header.counts[i];
        }
    }
    smvk::StaticMeshAllocation allocation{};
    std::vector<smvk::RayTracingInstance> instances;
    if (!ray_hulls::Upload(mesh.positions,
                           mesh.indices,
                           std::span(ranges).first(groups),
                           *m_context,
                           allocation,
                           instances))
        return false;
    const auto old = m_rayGroundAllocation;
    m_rayGroundAllocation = allocation;
    m_rayGroundInstances.swap(instances);
    m_rayGroundSlots = slots;
    m_world->terrainSource.rayGround = page;
    m_rayGroundPage = std::move(page);
    m_rayGroundFailed = m_rayGroundStale = false;
    ++m_rayGroundRevision;
    m_rayGroundTriangles = uint32_t(mesh.indices.size() / (3 * sizeof(uint32_t)));
    if (old.vertexAllocation)
        smvk::DeferFreeStaticMeshRanges(m_context, old.vertexAllocation, old.indexAllocation, 0);
    std::fprintf(stderr,
                 "[RayGround] installed generation=%llu quads=%u triangles=%u groups=%zu\n",
                 static_cast<unsigned long long>(m_rayGroundRevision),
                 mesh.header.quads,
                 m_rayGroundTriangles,
                 groups);
    return true;
}

void tour::WorldRenderer::InvalidateRayGround() {
    // Drop the binding once, without re-sampling or allocating on a stroke.
    // The old ranges remain alive for in-flight work until replacement/detach.
    if (m_world && m_world->terrainSource.rayGround) {
        m_world->terrainSource.rayGround.reset();
        m_rayGroundStale = true;
        m_rayGroundFailed = false;
    }
}
