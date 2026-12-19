// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
//
// Vulkan KHR ray-query acceleration world. Included by Vulkan/impl.cpp:
// shares its Volk/VMA context without exposing Vulkan in the RHI API.
// Compatible motion updates run on graphics. Incompatible worlds drain
// previous readers before replacing shared allocations and descriptors.
#include <array>
#include <bit>
#include <map>

namespace {
void GeometryDependency(VkCommandBuffer cmd,
                        VkPipelineStageFlags2 from,
                        VkAccessFlags2 writes,
                        VkPipelineStageFlags2 to,
                        VkAccessFlags2 reads) {
    VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    memory.srcStageMask = from;
    memory.srcAccessMask = writes;
    memory.dstStageMask = to;
    memory.dstAccessMask = reads;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &memory;
    vkCmdPipelineBarrier2(cmd, &dep);
}
} // namespace

void smvk::CommandBuffer::BeginRayGeometryUpdate() {
    // Position ranges also feed hit-normal fetches in the preceding flight.
    GeometryDependency(reinterpret_cast<VkCommandBuffer>(cmdOpaque_),
                       VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                       VK_ACCESS_2_MEMORY_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT);
}

void smvk::CommandBuffer::RefitRayGeometry(uint32_t baseVertex) {
    auto& ctx = *static_cast<VulkanResourceManager*>(graph_->ctx_.GetVulkanOpaque());
    if (!ctx.rtWorldReady_)
        return;
    const auto cmd = reinterpret_cast<VkCommandBuffer>(cmdOpaque_);
    constexpr auto build = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    constexpr auto read = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    constexpr auto write = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    auto update = [&](const VkAccelerationStructureGeometryKHR& geo,
                      VkAccelerationStructureKHR as,
                      uint32_t count,
                      VkAccelerationStructureTypeKHR type) {
        VkAccelerationStructureBuildGeometryInfoKHR info{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type = type;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR |
                     VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        info.srcAccelerationStructure = info.dstAccelerationStructure = as;
        info.geometryCount = 1;
        info.pGeometries = &geo;
        info.scratchData.deviceAddress = ctx.rtRefitScratch_.address;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount = count;
        const VkAccelerationStructureBuildRangeInfoKHR* ranges[] = {&range};
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &info, ranges);
    };
    bool changed = false;
    for (const auto& g : ctx.rtRefit_) {
        if (g.baseVertex != baseVertex)
            continue;
        // Wait for earlier queries and scratch users as well as the writer.
        GeometryDependency(cmd,
                           VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           VK_ACCESS_2_MEMORY_WRITE_BIT,
                           build,
                           read | write | VK_ACCESS_2_SHADER_READ_BIT);
        update(g.geometry,
               ctx.rtBlas_[g.index].handle,
               g.primitives,
               VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
        changed = true;
    }
    if (!changed)
        return;
    GeometryDependency(cmd, build, write, build, read | write);
    VkAccelerationStructureGeometryKHR instances{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    instances.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    instances.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instances.geometry.instances.data.deviceAddress = ctx.rtRefitInstances_.address;
    update(instances,
           ctx.rtTlas_.handle,
           ctx.rtRefitCount_,
           VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    GeometryDependency(cmd,
                       build | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       write | VK_ACCESS_2_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                       read | VK_ACCESS_2_SHADER_READ_BIT);
}

bool smvk::VulkanResourceManager::SupportsRayQueries() const {
    return g_rayQueriesSupported
        && vkCmdBuildAccelerationStructuresKHR
        && vkGetAccelerationStructureBuildSizesKHR
        && vkCreateAccelerationStructureKHR
        && vkDestroyAccelerationStructureKHR
        && vkGetAccelerationStructureDeviceAddressKHR;
}

void smvk::VulkanResourceManager::ReleaseRtAcceleration(RtAcceleration& as) {
    if (as.handle != VK_NULL_HANDLE)
        vkDestroyAccelerationStructureKHR(device_, as.handle, nullptr);
    if (as.buffer != VK_NULL_HANDLE)
        vmaDestroyBuffer(m_allocator, as.buffer, as.allocation);
    as = {};
}

void smvk::VulkanResourceManager::ClearRefitBuffers() {
    for (auto* b : {&rtRefitInstances_, &rtRefitScratch_}) {
        if (b->buffer)
            vmaDestroyBuffer(m_allocator, b->buffer, b->allocation);
        *b = {};
    }
    rtRefit_.clear();
    rtRefitCount_ = 0;
    rtNativeInstances_.clear();
    rtInstanceOffset_ = 0;
}

void smvk::VulkanResourceManager::ClearRayTracingTlas() {
    ClearRefitBuffers();
    ReleaseRtAcceleration(rtTlas_);
    rtTlasLayout_ = {};
    rtTlasMaintenance_ = {};
    if (rtMaterial_.buffer != VK_NULL_HANDLE)
        vmaDestroyBuffer(m_allocator, rtMaterial_.buffer, rtMaterial_.allocation);
    rtMaterial_ = {};
    rtWorldReady_ = false;
}

void smvk::VulkanResourceManager::ClearRtOpacityMicromaps() {
    for (RtOpacityMicromap& mm : rtOpacityMicromaps_) {
        if (mm.handle)
            vkDestroyMicromapEXT(device_, mm.handle, nullptr);
        if (mm.buffer)
            vmaDestroyBuffer(m_allocator, mm.buffer, mm.allocation);
        mm = {};
    }
    rtOpacityMicromaps_.clear();
}

void smvk::VulkanResourceManager::ClearRayTracingWorld() {
    // Caller must have drained in-flight graphics before releasing any AS.
    ClearRayTracingTlas();
    for (RtAcceleration& as : rtBlas_)
        ReleaseRtAcceleration(as);
    rtBlas_.clear();
    rtBlasCache_.clear();
    ClearRtOpacityMicromaps();
}

bool smvk::VulkanResourceManager::BuildRayTracingWorld(
    std::span<const RayTracingInstance> input, bool allowTlasRefit, uint64_t textureRevision)
{
    if (!SupportsRayQueries() || input.empty())
        return false;

    // Geometry is the shared static position/index heap, not a separate
    // CPU mesh copy. Wait for uploads only if fresh geometry is needed.
    const Buffer* positions = buffers_.get(staticVertexFmtHeap.m_staticVertexPosBuffer);
    const Buffer* indices = buffers_.get(staticVertexFmtHeap.m_staticIndexBuffer);
    if (!positions || !indices || !positions->deviceAddress || !indices->deviceAddress)
        return false;

    // Each unique indexed surface needs one BLAS. Transform-only copies
    // share that BLAS and become distinct TLAS instances.
    std::map<std::array<uint32_t, 8>, uint32_t> geometryIndex;
    std::vector<RayTracingInstance> uniqueGeometry, accepted;
    std::vector<uint32_t> blasForInstance;
    for (const RayTracingInstance& inst : input) {
        if (inst.updatable && inst.opacityMode)
            return false;
        if (inst.baseVertex < 0 || inst.vertexCount < 3 ||
            inst.indexCount < 3 || (inst.indexCount % 3) != 0)
            continue;
        const uint64_t vertexEnd = (uint64_t(inst.baseVertex) + inst.vertexCount) * 12ull;
        const uint64_t indexEnd = (uint64_t(inst.firstIndex) + inst.indexCount) * 4ull;
        if (vertexEnd > positions->allocBytes || indexEnd > indices->allocBytes)
            continue;
        // A mesh shared by two materials has different opacity patterns.
        const std::array<uint32_t, 8> key{ inst.firstIndex, inst.indexCount,
            uint32_t(inst.baseVertex), inst.vertexCount, inst.opacityMode | (inst.updatable ? 2u : 0u),
            inst.opacityTextureIndex, std::bit_cast<uint32_t>(inst.opacityFactor),
            std::bit_cast<uint32_t>(inst.opacityCutoff) };
        auto [it, added] = geometryIndex.emplace(key, uint32_t(uniqueGeometry.size()));
        if (added) uniqueGeometry.push_back(inst);
        accepted.push_back(inst);
        blasForInstance.push_back(it->second);
    }
    if (accepted.empty())
        return false;
    if (accepted.size() > 0x00ffffffu)
        return false;

    // Offsets alone are not identities: a retired page can be replaced
    // at the same offset. Snapshot once for TLAS and BLAS cache checks.
    const auto vertexRanges = staticVertexFmtHeap.m_staticVertexBlock.SnapshotAllocations();
    const auto indexRanges = staticVertexFmtHeap.m_staticIndexBlock.SnapshotAllocations();
    TlasLayout nextLayout;
    nextLayout.geometry.resize(uniqueGeometry.size());
    nextLayout.blasForInstance = blasForInstance;
    nextLayout.textureRevision = textureRevision;
    nextLayout.transforms.reserve(accepted.size());
    nextLayout.hitMaterials.reserve(accepted.size());
    for (const auto& inst : accepted) {
        nextLayout.transforms.push_back(inst.transform);
        auto& hit = nextLayout.hitMaterials.emplace_back();
        std::copy(inst.albedoEmissive.begin(), inst.albedoEmissive.end(), hit.begin());
        std::copy(inst.pbr.begin(), inst.pbr.end(), hit.begin() + 4);
    }
    for (const auto& [geometryKey, i] : geometryIndex) {
        const auto& g = uniqueGeometry[i];
        auto& key = nextLayout.geometry[i];
        std::copy(geometryKey.begin(), geometryKey.end(), key.begin());
        key[8] = StaticHeapArena::FindAllocation(
            vertexRanges, uint64_t(g.baseVertex), g.vertexCount);
        key[9] = StaticHeapArena::FindAllocation(
            indexRanges, uint64_t(g.firstIndex) * 4u, uint64_t(g.indexCount) * 4u);
        key[10] = positions->deviceAddress;
        key[11] = indices->deviceAddress;
        nextLayout.hasMasked |= g.opacityMode == 1u;
    }

    const bool previousReady = rtWorldReady_ && rtTlas_.handle &&
        rtBlas_.size() == uniqueGeometry.size() &&
        std::all_of(rtBlas_.begin(), rtBlas_.end(),
            [](const RtAcceleration& as) { return as.handle != VK_NULL_HANDLE; });
    const auto decision = rtTlasMaintenance_.Plan(
        rtTlasLayout_, nextLayout, previousReady, allowTlasRefit);
    const bool refit = decision.Refit();
    if (decision.CanReuseStorage(rtTlasLayout_, nextLayout) &&
        rtNativeInstances_.size() == accepted.size() && rtMaterial_.buffer &&
        rtRefitScratch_.buffer && rtRefitInstances_.buffer) {
        SMVK_PROFILE_STREAM("RayTracingMotion");
        // Motion changes neither descriptors nor BLAS addresses. Preserve
        // earlier flights' inputs until all readers on graphics have retired.
        const auto job = m_submitter->acquire();
        const auto cmd = m_submitter->GetCommandBuffer(job);
        constexpr auto build = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        constexpr auto read = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        constexpr auto write = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        GeometryDependency(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                           build | transfer, read | write | VK_ACCESS_2_TRANSFER_WRITE_BIT);

        // Only upload contiguous runs that moved. Each command owns its
        // bytes, including when several frames are in flight.
        for (size_t i = 0; i < accepted.size();) {
            const size_t first = i;
            while (i < accepted.size() && nextLayout.transforms[i] != rtTlasLayout_.transforms[i]) {
                auto& transform = rtNativeInstances_[i].transform;
                static_assert(sizeof(transform) == sizeof(TlasTransform));
                std::memcpy(&transform, nextLayout.transforms[i].data(), sizeof(transform));
                ++i;
            }
            if (i != first) {
                constexpr size_t stride = sizeof(VkAccelerationStructureInstanceKHR);
                RecordInlineUpdate(cmd, rtRefitInstances_.buffer, rtInstanceOffset_ + first * stride,
                                   rtNativeInstances_.data() + first, (i - first) * stride);
            }
            if (i < accepted.size())
                ++i; // unchanged row
        }
        GeometryDependency(cmd, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           build, read | VK_ACCESS_2_SHADER_READ_BIT);

        VkAccelerationStructureGeometryKHR geo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        geo.geometry.instances.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        geo.geometry.instances.data.deviceAddress = rtRefitInstances_.address;
        VkAccelerationStructureBuildGeometryInfoKHR info{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR |
                     VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        // A periodic rebalance still builds a fresh tree in the same allocation.
        info.mode = refit ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                          : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.srcAccelerationStructure = refit ? rtTlas_.handle : VK_NULL_HANDLE;
        info.dstAccelerationStructure = rtTlas_.handle;
        info.geometryCount = 1;
        info.pGeometries = &geo;
        info.scratchData.deviceAddress = rtRefitScratch_.address;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount = rtRefitCount_;
        const VkAccelerationStructureBuildRangeInfoKHR* ranges[] = {&range};
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &info, ranges);
        GeometryDependency(cmd, build, write, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           read | VK_ACCESS_2_SHADER_READ_BIT);
        m_submitter->submit(job);
        rtTlasMaintenance_.Commit(decision);
        rtTlasLayout_ = std::move(nextLayout);
        return true;
    }

    // Only the replacement path reads newly uploaded monoblocks or
    // invalidates resources and descriptor bindings shared by all flights.
    WaitForUploads();
    if (vkDeviceWaitIdle(device_) != VK_SUCCESS)
        return false;
    ClearRefitBuffers();
    std::vector<bool> reused(uniqueGeometry.size(), refit);
    size_t reusedCount = refit ? uniqueGeometry.size() : 0;
    if (refit) {
        // Exact live layout, texture revision and instance order match.
        // Retain TLAS, BLAS and micromaps through the in-place UPDATE.
        rtWorldReady_ = false;
    } else {
        ClearRayTracingTlas();
        auto previousBlas = std::move(rtBlas_);
        auto previousCache = std::move(rtBlasCache_);
        rtBlas_.clear();
        rtBlas_.resize(uniqueGeometry.size());
        rtBlasCache_.clear();
        for (size_t i = 0; i < uniqueGeometry.size(); ++i) {
            const auto& g = uniqueGeometry[i];
            const auto& key = nextLayout.geometry[i];
            // Masked BLAS are retained only for compatible TLAS refits.
            // On a fresh build, rebuild their micromaps as before.
            if (g.opacityMode != 0u || !key[8] || !key[9])
                continue;
            rtBlasCache_.emplace(key, i);
            const auto hit = previousCache.find(key);
            if (hit == previousCache.end() || hit->second >= previousBlas.size())
                continue;
            auto& old = previousBlas[hit->second];
            if (!old.handle)
                continue;
            rtBlas_[i] = old;
            old = {};
            reused[i] = true;
            ++reusedCount;
        }
        // Old TLAS is gone and the device idle. Destroy masked BLAS
        // before their micromaps, then build replacement micromaps.
        for (auto& as : previousBlas)
            ReleaseRtAcceleration(as);
        ClearRtOpacityMicromaps();
        if (!BuildOpacityMicromaps(uniqueGeometry)) {
            ClearRayTracingWorld();
            return false;
        }
    }

    struct TempBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VkDeviceAddress address = 0;
        void* mapped = nullptr;
    };
    auto drop = [this](TempBuffer& b) {
        if (b.buffer != VK_NULL_HANDLE)
            vmaDestroyBuffer(m_allocator, b.buffer, b.allocation);
        b = {};
    };
    auto alloc = [this](VkDeviceSize bytes, VkBufferUsageFlags usage,
                      bool hostVisible, TempBuffer& out) {
        VkBufferCreateInfo ci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        ci.size = bytes;
        ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo aci{};
        aci.usage = hostVisible ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST
                                : VMA_MEMORY_USAGE_GPU_ONLY;
        if (hostVisible) {
            aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
                | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        }
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(m_allocator, &ci, &aci, &out.buffer,
                &out.allocation, &info) != VK_SUCCESS)
            return false;
        out.mapped = info.pMappedData;
        VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        ai.buffer = out.buffer;
        out.address = vkGetBufferDeviceAddress(device_, &ai);
        if (!out.address) {
            vmaDestroyBuffer(m_allocator, out.buffer, out.allocation);
            out = {};
            return false;
        }
        return true;
    };
    auto makeAs = [this, &alloc](VkDeviceSize bytes,
                            VkAccelerationStructureTypeKHR type, RtAcceleration& out) {
        TempBuffer b{};
        if (!alloc(bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                   false, b))
            return false;
        VkAccelerationStructureCreateInfoKHR ci{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
        ci.buffer = b.buffer;
        ci.size = bytes;
        ci.type = type;
        if (vkCreateAccelerationStructureKHR(device_, &ci, nullptr,
                &out.handle) != VK_SUCCESS) {
            vmaDestroyBuffer(m_allocator, b.buffer, b.allocation);
            return false;
        }
        out.buffer = b.buffer;
        out.allocation = b.allocation;
        return true;
    };
    // Publish hit materials in TLAS order. Both ray-query shaders index
    // this table with CommittedInstanceIndex.
    {
        if (rtMaterial_.buffer != VK_NULL_HANDLE)
            vmaDestroyBuffer(m_allocator, rtMaterial_.buffer, rtMaterial_.allocation);
        rtMaterial_ = {};
        TempBuffer matBuf{};
        if (alloc(accepted.size() * 48ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true,
                  matBuf)) {
            auto* dst = static_cast<float*>(matBuf.mapped);
            for (size_t i = 0; i < accepted.size(); ++i) {
                for (uint32_t c = 0; c < 4; ++c)
                    dst[i * 12 + c] = accepted[i].albedoEmissive[c];
                for (uint32_t c = 0; c < 4; ++c)
                    dst[i * 12 + 4 + c] = accepted[i].pbr[c];
                // Geometry mapping for the DDGI hit-normal fetch: the absolute
                // index/vertex offsets of this instance's triangles in the
                // shared static monoblocks (the same offsets the BLAS uses).
                dst[i * 12 + 8] = std::bit_cast<float>(accepted[i].firstIndex);
                dst[i * 12 + 9] = std::bit_cast<float>(uint32_t(accepted[i].baseVertex));
                dst[i * 12 + 10] = 0.0f;
                dst[i * 12 + 11] = 0.0f;
            }
            vmaFlushAllocation(m_allocator, matBuf.allocation, 0, VK_WHOLE_SIZE);
            rtMaterial_.buffer = matBuf.buffer;
            rtMaterial_.allocation = matBuf.allocation;
            rtMaterial_.address = matBuf.address;
        }
    }
    auto getGeometry = [&](const RayTracingInstance& inst) {
        VkAccelerationStructureGeometryKHR geo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
        geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        // Geometry-level FORCE_OPAQUE overrides the attached OMM;
        // masked triangles must let hardware honor transparent microcells.
        geo.flags = inst.opacityMode == 1u ? 0u : VK_GEOMETRY_OPAQUE_BIT_KHR;
        geo.geometry.triangles.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        geo.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        geo.geometry.triangles.vertexData.deviceAddress =
            positions->deviceAddress + uint64_t(inst.baseVertex) * 12ull;
        geo.geometry.triangles.vertexStride = 12;
        geo.geometry.triangles.maxVertex = inst.vertexCount - 1;
        geo.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
        geo.geometry.triangles.indexData.deviceAddress =
            indices->deviceAddress + uint64_t(inst.firstIndex) * 4ull;
        return geo;
    };
    auto getInfo = [](VkAccelerationStructureTypeKHR type,
                      const VkAccelerationStructureGeometryKHR* geo) {
        VkAccelerationStructureBuildGeometryInfoKHR build{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
        build.type = type;
        build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        build.geometryCount = 1;
        build.pGeometries = geo;
        return build;
    };

    // The scratch buffer is shared between builds; barriers serialize
    // scratch reuse. A single submission builds cache misses and the TLAS.
    std::vector<VkAccelerationStructureBuildSizesInfoKHR> blasSizes(uniqueGeometry.size());
    // Keep pNext attachment/usage structures stable through BOTH the
    // BLAS size query and the recorded build command.
    std::vector<VkMicromapUsageEXT> ommUsages(uniqueGeometry.size());
    std::vector<VkAccelerationStructureTrianglesOpacityMicromapEXT>
        ommAttachments(uniqueGeometry.size());
    for (size_t i = 0; i < uniqueGeometry.size(); ++i) {
        if (i >= rtOpacityMicromaps_.size() || !rtOpacityMicromaps_[i].handle)
            continue;
        auto& u = ommUsages[i];
        u.count = uniqueGeometry[i].indexCount / 3u;
        u.subdivisionLevel = 2u;
        u.format = VK_OPACITY_MICROMAP_FORMAT_2_STATE_EXT;
        auto& a = ommAttachments[i];
        a.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_TRIANGLES_OPACITY_MICROMAP_EXT;
        a.indexType = VK_INDEX_TYPE_NONE_KHR;
        a.baseTriangle = 0;
        a.usageCountsCount = 1;
        a.pUsageCounts = &u;
        a.micromap = rtOpacityMicromaps_[i].handle;
    }
    auto attachOpacity = [&](VkAccelerationStructureGeometryKHR& geo, size_t i) {
        if (i < ommAttachments.size() && ommAttachments[i].micromap)
            geo.geometry.triangles.pNext = &ommAttachments[i];
    };
    VkDeviceSize scratchMax = 0, updateMax = 0;
    for (size_t i = 0; i < uniqueGeometry.size(); ++i) {
        const auto& g = uniqueGeometry[i];
        if (reused[i] && !g.updatable) continue;
        auto geo = getGeometry(uniqueGeometry[i]);
        attachOpacity(geo, i);
        auto bi = getInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geo);
        if (g.updatable) {
            bi.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
            rtRefit_.push_back({uint32_t(g.baseVertex), g.indexCount/3, uint32_t(i), geo});
        }
        auto& sz = blasSizes[i];
        sz.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        uint32_t primitives = uniqueGeometry[i].indexCount / 3;
        vkGetAccelerationStructureBuildSizesKHR(device_,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &primitives, &sz);
        if (g.updatable)
            updateMax = std::max(updateMax, sz.updateScratchSize);
        if (reused[i]) continue;
        scratchMax = std::max(scratchMax, sz.buildScratchSize);
        if (!makeAs(sz.accelerationStructureSize,
                VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, rtBlas_[i])) {
            ClearRayTracingWorld();
            return false;
        }
    }

    std::vector<VkAccelerationStructureInstanceKHR> nativeInstances;
    nativeInstances.reserve(accepted.size());
    for (size_t i = 0; i < accepted.size(); ++i) {
        VkAccelerationStructureInstanceKHR native{};
        for (uint32_t row = 0; row < 3; ++row)
            for (uint32_t col = 0; col < 4; ++col)
                native.transform.matrix[row][col] = accepted[i].transform[row * 4 + col];
        native.instanceCustomIndex = uint32_t(i) & 0x00ffffffu;
        native.mask = 0xff;
        native.instanceShaderBindingTableRecordOffset = 0;
        native.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        VkAccelerationStructureDeviceAddressInfoKHR addressInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
        addressInfo.accelerationStructure = rtBlas_[blasForInstance[i]].handle;
        native.accelerationStructureReference =
            vkGetAccelerationStructureDeviceAddressKHR(device_, &addressInfo);
        nativeInstances.push_back(native);
    }

    TempBuffer instanceBuffer{}, scratchBuffer{};
    auto fail = [&]() {
        drop(instanceBuffer);
        drop(scratchBuffer);
        ClearRayTracingWorld();
        return false;
    };
    const VkDeviceSize instancesBytes =
        VkDeviceSize(nativeInstances.size()) * sizeof(VkAccelerationStructureInstanceKHR);
    if (!alloc(instancesBytes + 16,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            true, instanceBuffer))
        return fail();
    const VkDeviceSize instPad = (16 - (instanceBuffer.address % 16)) % 16;
    if (!instanceBuffer.mapped)
        return fail();
    std::memcpy(static_cast<char*>(instanceBuffer.mapped) + instPad,
        nativeInstances.data(), size_t(instancesBytes));
    vmaFlushAllocation(m_allocator, instanceBuffer.allocation, 0, VK_WHOLE_SIZE);

    VkAccelerationStructureGeometryKHR instancesGeo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    instancesGeo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    instancesGeo.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instancesGeo.geometry.instances.arrayOfPointers = VK_FALSE;
    instancesGeo.geometry.instances.data.deviceAddress =
        instanceBuffer.address + instPad;
    auto tlasBuild = getInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &instancesGeo);
    // Every fresh TLAS must opt into UPDATE at its initial build.
    tlasBuild.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    VkAccelerationStructureBuildSizesInfoKHR tlasSize{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    const uint32_t instanceCount = uint32_t(nativeInstances.size());
    vkGetAccelerationStructureBuildSizesKHR(device_,
        VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBuild,
        &instanceCount, &tlasSize);
    updateMax = std::max({updateMax, tlasSize.updateScratchSize, tlasSize.buildScratchSize});
    scratchMax = std::max(scratchMax, updateMax);
    if (refit) {
        tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        tlasBuild.srcAccelerationStructure = rtTlas_.handle;
    } else if (!makeAs(tlasSize.accelerationStructureSize,
            VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, rtTlas_)) {
        return fail();
    }

    VkPhysicalDeviceAccelerationStructurePropertiesKHR props{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR };
    VkPhysicalDeviceProperties2 props2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props };
    vkGetPhysicalDeviceProperties2(physicalDevice_, &props2);
    const VkDeviceSize alignment =
        std::max<VkDeviceSize>(256, props.minAccelerationStructureScratchOffsetAlignment);
    if (!alloc(scratchMax + alignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               false, scratchBuffer))
        return fail();
    const VkDeviceAddress scratchAddress =
        (scratchBuffer.address + alignment - 1) / alignment * alignment;

    const CommandSubmitHandle job = m_submitter->acquire();
    const VkCommandBuffer cmd = m_submitter->GetCommandBuffer(job);
    auto asBarrier = [&](VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        mb.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        mb.dstStageMask = dstStage;
        mb.dstAccessMask = dstAccess;
        VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &dep);
    };
    // The source position/index monoblocks can have just completed staged
    // uploads. Establish a graphics-queue visibility dependency for AS
    // reads even if their original upload barrier targeted vertex input.
    VkMemoryBarrier2 inputBarrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    inputBarrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    inputBarrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    inputBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    inputBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
        VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    if (SupportsOpacityMicromaps())
        inputBarrier.dstAccessMask |= VK_ACCESS_2_MICROMAP_READ_BIT_EXT;
    VkDependencyInfo inputDependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    inputDependency.memoryBarrierCount = 1;
    inputDependency.pMemoryBarriers = &inputBarrier;
    vkCmdPipelineBarrier2(cmd, &inputDependency);
    for (size_t i = 0; i < uniqueGeometry.size(); ++i) {
        if (reused[i]) continue;
        auto geo = getGeometry(uniqueGeometry[i]);
        attachOpacity(geo, i);
        auto bi = getInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geo);
        if (uniqueGeometry[i].updatable)
            bi.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        bi.dstAccelerationStructure = rtBlas_[i].handle;
        bi.scratchData.deviceAddress = scratchAddress;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount = uniqueGeometry[i].indexCount / 3;
        const VkAccelerationStructureBuildRangeInfoKHR* ranges[] = { &range };
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bi, ranges);
        asBarrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    }
    tlasBuild.dstAccelerationStructure = rtTlas_.handle;
    tlasBuild.scratchData.deviceAddress = scratchAddress;
    VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
    tlasRange.primitiveCount = instanceCount;
    const VkAccelerationStructureBuildRangeInfoKHR* tlasRanges[] = { &tlasRange };
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tlasBuild, tlasRanges);
    asBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    m_submitter->submit(job);
    m_submitter->wait(job);
    {
        rtNativeInstances_ = std::move(nativeInstances);
        rtInstanceOffset_ = instPad;
        rtRefitInstances_ = {instanceBuffer.buffer, instanceBuffer.allocation,
                             instanceBuffer.address + instPad};
        // A large static mesh can dominate initial scratch. Keep only the
        // update working set when possible. The build buffer is a safe
        // fallback under memory pressure.
        TempBuffer smaller{};
        if (scratchMax > updateMax + 1024 * 1024 &&
            alloc(updateMax + alignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, smaller)) {
            drop(scratchBuffer);
            scratchBuffer = smaller;
        }
        rtRefitScratch_ = {scratchBuffer.buffer, scratchBuffer.allocation,
                           (scratchBuffer.address + alignment - 1) / alignment * alignment};
        rtRefitCount_ = instanceCount;
    }

    // The TLAS is now complete. The device is idle and each flight's
    // descriptor set may be updated without racing a pending shader read.
    VkWriteDescriptorSetAccelerationStructureKHR asInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR };
    asInfo.accelerationStructureCount = 1;
    asInfo.pAccelerationStructures = &rtTlas_.handle;
    for (uint32_t f = 0; f < smvk::limits::MaxFramesInFlight; ++f) {
        VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &asInfo };
        write.dstSet = defaultDescriptorSets_[f];
        write.dstBinding = smvk::Bindings::kBinding_RayTracingScene;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
    }
    rtTlasMaintenance_.Commit(decision);
    rtTlasLayout_ = std::move(nextLayout);
    rtWorldReady_ = true;
    std::fprintf(stderr, "[RayShadows] BLAS=%zu built=%zu reused=%zu TLAS instances=%u "
        "mode=%s reason=%s moved=%llu motion_refits=%u\n",
        rtBlas_.size(), rtBlas_.size() - reusedCount, reusedCount, instanceCount,
        refit ? "update" : "build", TlasMaintenanceReasonName(decision.reason),
        static_cast<unsigned long long>(decision.moved), rtTlasMaintenance_.motionRefits);
    return true;
}
