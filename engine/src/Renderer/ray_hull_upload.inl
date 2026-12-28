// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Included once by WorldRenderer.cpp. No access to placement tiles or
// height fields here. These are final positions, indices and ranges.
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Renderer/geometry_upload.h>
#include <Engine/Renderer/vertex_pack.h>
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

inline bool Upload(const Asset& bake, smvk::ResourceManager& ctx,
                   smvk::StaticMeshAllocation& allocation,
                   std::vector<smvk::RayTracingInstance>& output) {
    if (bake.indices.empty())
        return true;
    output.reserve(bake.ranges.size());
    static_assert(sizeof(Point) == sizeof(PackedVertexPosition));
    smvk::StaticGeometrySource src{};
    src.vertexCount = uint32_t(bake.vertices.size());
    src.indexCount = uint32_t(bake.indices.size());
    src.shadeSrc = sizeof(Point) * src.vertexCount;
    src.idxSrc = src.shadeSrc + sizeof(PackedVertexShading) * src.vertexCount;
    src.aabbMin = glm::vec3(FLT_MAX);
    src.aabbMax = -src.aabbMin;
    for (const auto& p : bake.vertices) {
        src.aabbMin = glm::min(src.aabbMin, glm::vec3(p.x,p.y,p.z));
        src.aabbMax = glm::max(src.aabbMax, glm::vec3(p.x,p.y,p.z));
    }
    // RT reads positions only. Zero the unused shading stream required by
    // the common static geometry service, and stage all ranges atomically.
    // A dense bake can exceed the remaining frame scratch on large worlds.
    std::vector<uint8_t> blob(src.idxSrc + sizeof(uint32_t)*src.indexCount);
    std::memcpy(blob.data(), bake.vertices.data(), src.shadeSrc);
    std::memcpy(blob.data() + src.idxSrc, bake.indices.data(), sizeof(uint32_t)*src.indexCount);
    auto uploaded = smvk::UploadStaticGeometry(ctx, blob.data(), std::span(&src, 1));
    if (uploaded.empty())
        return false;
    ctx.FlushUploads();
    ctx.WaitForUploads();
    allocation = uploaded.front().alloc;
    const auto& surface = uploaded.front().mesh.geometry.surfaces.front();
    uint32_t first = surface.firstIndex;
    for (const auto& range : bake.ranges) {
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
    if (!m_context || !m_world || !m_context->SupportsRayQueries() ||
        !ray_hulls::Decode(bytes, asset))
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
    if (!ray_hulls::Upload(asset, *m_context, allocation, instances))
        return false;
    const auto old = m_hullAllocation;
    m_hullAllocation = allocation;
    m_hullInstances.swap(instances);
    m_hullMaterials.swap(materials);
    m_hullUris.swap(uris);
    m_hullLowerCount = lower;
    m_hullStats = asset.stats;
    m_hullPlan = asset.plan;
    m_hullsFailed = false;
    ++m_hullGeneration;
    if (old.vertexAllocation)
        smvk::DeferFreeStaticMeshRanges(m_context, old.vertexAllocation, old.indexAllocation, 0);
    std::fprintf(stderr, "[RayHulls] installed generation=%llu bytes=%zu tiles=%u triangles=%u ranges=%zu\n",
                 static_cast<unsigned long long>(m_hullGeneration), bytes.size(),
                 m_hullStats.tiles, m_hullStats.triangles, m_hullInstances.size());
    return true;
}
