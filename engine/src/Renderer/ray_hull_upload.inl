// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Included once by WorldRenderer.cpp. Keep the CPU bake independent of
// the world, Vulkan and the static heap's allocation lifetime.
#include <Engine/Renderer/geometry_upload.h>
#include <Engine/Renderer/vertex_pack.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Rendergraph/placement_pass.h>
#include <glm/gtc/quaternion.hpp>
#include <cfloat>

namespace tour::ray_hulls {
inline void CollectCanopy(Bake& bake, const PlacementWorldRuntime& rt, uint32_t material,
                          std::vector<TreeCylinder>& trees) {
    std::array<TrunkShape, 8> shapes{};
    const auto& palette = rt.layer->prototypes;
    if (!palette.size() || palette.size() > shapes.size())
        return;
    for (size_t i = 0; i < palette.size(); ++i) {
        const auto& p = palette.at(uint32_t(i));
        const auto size = p.boundsMax - p.boundsMin;
        // Prototype cull bounds carry half a metre of wind margin per side.
        shapes[i] = {std::max(.1f, (size.x + size.z - 2.f) * .25f),
                     rt.prototypeY[i].y - rt.prototypeY[i].x};
    }
    for (const auto& tile : rt.active) {
        if (!tile.published || bake.overflow)
            continue;
        trees.clear();
        const auto& d = tile.data.domain;
        QueryCanopy(tile.data, tile.key.tile, std::span(shapes).first(palette.size()),
                    d.extentMin, d.extentMax, trees);
        for (const auto& tree : trees) {
            const float y = tree.root.y + tree.scale * rt.prototypeY[tree.species].x;
            bake.Add({tree.root.x, tree.root.z, y, y + tree.height,
                      tree.radius, tree.radius, material, true});
        }
    }
}

// PointInstancer stores tile-local palette indices and XYZW rotations.
// Never reuse cook-time heap offsets. Use the same mesh URI as raster.
inline void CollectPlaced(Bake& bake, const World& world) {
    for (const auto& set : world.BakedPlacementCookedData()) {
        // A cooked cloud may reference a prototype with no ordinary draw
        // item. Its bounds remain usable with the neutral hit material.
        FrameVector<uint32_t> materials{LinearAllocatorSTL<uint32_t>{&FrameAllocator()}};
        materials.resize(set.protoGeometry.size(), UINT32_MAX);
        for (size_t id = 0; id < materials.size() && id < set.protoUris.size(); ++id) {
            if (set.protoUris[id].empty())
                continue;
            for (const auto& item : world.drawItems) {
                if (item.mesh >= world.meshLocations.size())
                    continue;
                const auto& loc = world.meshLocations[item.mesh];
                if (loc.cluster && loc.cluster->FindMeshByUri(set.protoUris[id]) == loc.handle) {
                    materials[id] = item.material;
                    break;
                }
            }
        }
        for (const auto& tile : set.tiles) {
            if (bake.overflow)
                return;
            for (const auto& inst : tile.instances) {
                if (inst.prototypeId >= tile.localProtos.size())
                    continue;
                const auto id = tile.localProtos[inst.prototypeId];
                if (id >= set.protoGeometry.size())
                    continue;
                const auto& p = set.protoGeometry[id];
                if (!p.indexCount)
                    continue;
                const auto material = materials[id];
                const auto* mat = material == UINT32_MAX ? nullptr : world.GetMaterial(material);
                if (mat && mat->alphaMode == AlphaMode::Blend)
                    continue;
                const auto r = inst.rotation;
                if (!(glm::dot(r,r) > 1.e-8f))
                    continue;
                const auto rot = glm::mat3_cast(glm::normalize(glm::quat(r.w,r.x,r.y,r.z)));
                const auto center = inst.position +
                    rot * ((p.boundsMin + p.boundsMax) * .5f * inst.scale);
                const auto h = glm::abs((p.boundsMax - p.boundsMin) * .5f * inst.scale);
                const auto radius = glm::abs(rot[0])*h.x + glm::abs(rot[1])*h.y +
                                    glm::abs(rot[2])*h.z;
                bake.Add({center.x, center.z, center.y-radius.y, center.y+radius.y,
                          radius.x, radius.z, material, mat && mat->alphaMode == AlphaMode::Mask});
            }
        }
    }
}

// Sort strips into contiguous material ranges. This compiles the categorical
// height-map texels into ordinary hit records. No extra BDA or shader ABI,
// and each material/layer costs one TLAS entry across the entire bake.
inline bool Publish(Bake& bake, smvk::ResourceManager& ctx,
             smvk::StaticMeshAllocation& allocation,
             std::vector<smvk::RayTracingInstance>& output, std::vector<uint32_t>& materials,
             uint32_t& lowerCount) {
    output.clear();
    lowerCount = 0;
    materials.clear();
    if (bake.indices.empty())
        return true;
    std::sort(bake.runs.begin(), bake.runs.end(), [](Run a, Run b) {
        return std::tie(a.upper,a.material,a.first) < std::tie(b.upper,b.material,b.first);
    });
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
    FrameVector<uint8_t> blob{LinearAllocatorSTL<uint8_t>{&FrameAllocator()}};
    blob.resize(src.idxSrc + sizeof(uint32_t)*src.indexCount);
    std::memcpy(blob.data(), bake.vertices.data(), src.shadeSrc);
    uint32_t cursor = 0;
    for (const auto& run : bake.runs) {
        std::memcpy(blob.data() + src.idxSrc + sizeof(uint32_t)*cursor,
                    bake.indices.data()+run.first, sizeof(uint32_t)*run.count);
        cursor += run.count;
    }
    auto uploaded = smvk::UploadStaticGeometry(ctx, blob.data(), std::span(&src, 1));
    if (uploaded.empty())
        return false;
    ctx.FlushUploads();
    ctx.WaitForUploads();
    allocation = uploaded.front().alloc;
    const auto& surface = uploaded.front().mesh.geometry.surfaces.front();
    uint32_t first = surface.firstIndex;
    for (size_t i = 0; i < bake.runs.size();) {
        const auto run = bake.runs[i];
        smvk::RayTracingInstance inst{};
        inst.firstIndex = first;
        inst.baseVertex = surface.baseVertex;
        inst.vertexCount = src.vertexCount;
        inst.transform[0] = inst.transform[5] = inst.transform[10] = 1.f;
        do {
            inst.indexCount += bake.runs[i++].count;
        } while (i < bake.runs.size() && bake.runs[i].material == run.material &&
                 bake.runs[i].upper == run.upper);
        first += inst.indexCount;
        materials.push_back(run.material);
        output.push_back(inst);
        lowerCount += !run.upper;
    }
    return true;
}
} // namespace tour::ray_hulls
