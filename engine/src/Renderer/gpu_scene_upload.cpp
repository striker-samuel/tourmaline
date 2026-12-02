// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/gpu_scene_pages.h>
#include <Engine/Renderer/gpu_scene_upload.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <utility>

namespace tour::gpu_scene {
namespace {
constexpr uint32_t Flights = smvk::limits::MaxFramesInFlight;

template <typename T> struct Mirror {
    std::array<smvk::Holder<smvk::BufferHandle>, Flights> buffers{};
    std::array<size_t, Flights> capacityRows{};
};

template <typename Payload>
bool PublishTable(smvk::ResourceManager& ctx,
                  Table<Payload, Flights>& table,
                  Mirror<Payload>& mirror,
                  uint32_t flight,
                  const char* name) {
    if (table.Size() == 0)
        return true; // empty table has a null GPU address

    // Grow by complete, row-aligned 64 KiB logical pages. Every table
    // remains ONE contiguous BDA allocation; the GPU does not need a page
    // table or an additional pointer chase. VMA manages the physical bins.
    size_t requiredRows = 0;
    size_t requiredBytes = 0;
    using Pages = TablePageLayout<Payload>;
    if (!Pages::Capacity(table.Size(), requiredRows) || !Pages::Bytes(table.Size(), requiredBytes))
        return false;
    bool fullCopy = false;
    if (mirror.capacityRows[flight] < table.Size() || mirror.buffers[flight].empty()) {
        auto next = ctx.CreateGpuSceneBuffer(requiredBytes, name);
        if (next.empty())
            return false;
        // Holder replacement is deferred until old GPU flights retire.
        mirror.buffers[flight] = std::move(next);
        mirror.capacityRows[flight] = requiredRows;
        fullCopy = true;
    }
    return table.Publish(
        flight, fullCopy, [&](size_t destination, const void* bytes, size_t count) {
            ctx.UploadDataToBuffer(
                mirror.buffers[flight],
                bytes,
                count,
                smvk::PipelineStage(smvk::PipelineStageBit_Compute | smvk::PipelineStageBit_Vertex),
                smvk::AccessFlags::ShaderRead,
                0,
                destination);
            return true;
        });
}

template <typename Payload>
uint64_t Address(const smvk::ResourceManager& ctx, const Mirror<Payload>& mirror, uint32_t flight) {
    if (flight >= Flights || mirror.buffers[flight].empty())
        return 0;
    return ctx.GetBufferDeviceAddress(mirror.buffers[flight]);
}
} // namespace

struct Uploader::Impl {
    Mirror<Mesh> meshes;
    Mirror<Lod> lods;
    Mirror<Submesh> submeshes;
    Mirror<Instance> instances;
    Mirror<HierarchyInstance> hierarchyInstances;
    Mirror<HierarchyTransform> hierarchyTransforms;
    Mirror<Leaf> leaves;
    Mirror<LeafMember> leafMembers;
};

Uploader::Uploader() : impl_(std::make_unique<Impl>()) {}
Uploader::~Uploader() = default;

bool Uploader::Publish(smvk::ResourceManager& ctx, RenderDatabase& scene, uint32_t flight) {
    if (flight >= Flights)
        return false;
    // The tables are independent publications. A failure retains pending
    // rows for the failing table; callers must NOT consume a partial frame
    // snapshot, and must retry Publish before recording GPU work.
    const bool diag = [] {
        const char* e = std::getenv("TOURMALINE_UPLOAD_DIAG");
        return e && std::atoi(e) != 0;
    }();
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok =
        PublishTable(ctx, scene.meshes, impl_->meshes, flight, "GPU scene meshes") &&
        PublishTable(ctx, scene.lods, impl_->lods, flight, "GPU scene LODs") &&
        PublishTable(ctx, scene.submeshes, impl_->submeshes, flight, "GPU scene submeshes") &&
        PublishTable(ctx, scene.instances, impl_->instances, flight, "GPU scene instances") &&
        PublishTable(ctx,
                     scene.hierarchyInstances,
                     impl_->hierarchyInstances,
                     flight,
                     "GPU scene hierarchy instances") &&
        PublishTable(ctx,
                     scene.hierarchyTransforms,
                     impl_->hierarchyTransforms,
                     flight,
                     "GPU scene hierarchy transforms") &&
        PublishTable(ctx, scene.leaves, impl_->leaves, flight, "GPU scene leaves") &&
        PublishTable(ctx, scene.leafMembers, impl_->leafMembers, flight, "GPU scene leaf members");
    if (diag) {
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        std::fprintf(stderr,
                     "[Upload] instances=%u (%.2f MB) hierarchyInst=%u hierarchyTransform=%u "
                     "leaves=%u members=%u publishMs=%.3f\n",
                     scene.instances.LiveCount(),
                     double(scene.instances.Size()) * double(sizeof(Row<Instance>)) /
                         (1024.0 * 1024.0),
                     scene.hierarchyInstances.LiveCount(),
                     scene.hierarchyTransforms.LiveCount(),
                     scene.leaves.LiveCount(),
                     scene.leafMembers.LiveCount(),
                     ms);
    }
    return ok;
}

Addresses Uploader::DeviceAddresses(const smvk::ResourceManager& ctx, uint32_t flight) const {
    return {Address(ctx, impl_->meshes, flight),
            Address(ctx, impl_->lods, flight),
            Address(ctx, impl_->submeshes, flight),
            Address(ctx, impl_->instances, flight),
            Address(ctx, impl_->hierarchyInstances, flight),
            Address(ctx, impl_->hierarchyTransforms, flight),
            Address(ctx, impl_->leaves, flight),
            Address(ctx, impl_->leafMembers, flight)};
}

} // namespace tour::gpu_scene
