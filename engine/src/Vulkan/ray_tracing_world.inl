// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
//
// Vulkan KHR ray-query acceleration world. Included by Vulkan/impl.cpp:
// shares its Volk/VMA context without exposing Vulkan in the RHI API.
// Topology and material changes use a synchronous build. Transform-only
// updates use the acquired flight's graphics command buffer.
#include "../RHI/blas_build_batch.h"
#include <array>
#include <bit>
#include <map>

namespace {
VkAccelerationStructureInstanceKHR RayWorldInstance(VkDevice device,
                                                    VkAccelerationStructureKHR blas,
                                                    uint32_t index,
                                                    const smvk::TlasTransform& transform) {
    VkAccelerationStructureInstanceKHR native{};
    static_assert(sizeof(native.transform) == sizeof(transform));
    std::memcpy(&native.transform, transform.data(), sizeof(transform));
    native.instanceCustomIndex = index & 0x00ffffffu;
    native.mask = 0xff;
    native.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    VkAccelerationStructureDeviceAddressInfoKHR info{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    info.accelerationStructure = blas;
    native.accelerationStructureReference =
        vkGetAccelerationStructureDeviceAddressKHR(device, &info);
    return native;
}

void PublishRayWorld(VkDevice device, VkDescriptorSet set, VkAccelerationStructureKHR tlas) {
    VkWriteDescriptorSetAccelerationStructureKHR asInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    asInfo.accelerationStructureCount = 1;
    asInfo.pAccelerationStructures = &tlas;
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &asInfo};
    write.dstSet = set;
    write.dstBinding = smvk::Bindings::kBinding_RayTracingScene;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}
} // namespace

bool smvk::VulkanResourceManager::SupportsRayQueries() const {
    return g_deviceState.caps.rayQueriesSupported && vkCmdBuildAccelerationStructuresKHR &&
           vkGetAccelerationStructureBuildSizesKHR && vkCreateAccelerationStructureKHR &&
           vkDestroyAccelerationStructureKHR && vkGetAccelerationStructureDeviceAddressKHR;
}

void smvk::VulkanResourceManager::ReleaseRtAcceleration(RtAcceleration& as) {
    if (as.handle != VK_NULL_HANDLE)
        vkDestroyAccelerationStructureKHR(device_, as.handle, nullptr);
    if (as.buffer != VK_NULL_HANDLE)
        vmaDestroyBuffer(m_allocator, as.buffer, as.allocation);
    as = {};
}

void smvk::VulkanResourceManager::DropRtBuffer(RtBuffer& b) {
    if (b.buffer != VK_NULL_HANDLE)
        vmaDestroyBuffer(m_allocator, b.buffer, b.allocation);
    b = {};
}

bool smvk::VulkanResourceManager::AllocRtBuffer(VkDeviceSize bytes,
                                                VkBufferUsageFlags usage,
                                                bool hostVisible,
                                                RtBuffer& out) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = bytes;
    ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo aci{};
    aci.usage = hostVisible ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_GPU_ONLY;
    if (hostVisible) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
        aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    }
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(m_allocator, &ci, &aci, &out.buffer, &out.allocation, &info) != VK_SUCCESS)
        return false;
    out.mapped = info.pMappedData;
    VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    ai.buffer = out.buffer;
    out.address = vkGetBufferDeviceAddress(device_, &ai);
    if (!out.address) {
        vmaDestroyBuffer(m_allocator, out.buffer, out.allocation);
        out = {};
        return false;
    }
    return true;
}

bool smvk::VulkanResourceManager::CreateRtAcceleration(VkDeviceSize bytes,
                                                       VkAccelerationStructureTypeKHR type,
                                                       RtAcceleration& out) {
    RtBuffer b{};
    if (!AllocRtBuffer(bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false, b))
        return false;
    VkAccelerationStructureCreateInfoKHR ci{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer = b.buffer;
    ci.size = bytes;
    ci.type = type;
    if (vkCreateAccelerationStructureKHR(device_, &ci, nullptr, &out.handle) != VK_SUCCESS) {
        vmaDestroyBuffer(m_allocator, b.buffer, b.allocation);
        return false;
    }
    out.buffer = b.buffer;
    out.allocation = b.allocation;
    return true;
}

void smvk::VulkanResourceManager::ClearRtMotion() {
    for (auto& f : rtFlights_) {
        ReleaseRtAcceleration(f.tlas);
        DropRtBuffer(f.instances);
        DropRtBuffer(f.scratch);
        f = {};
    }
    rtMotionTransforms_.clear();
    rtMotionRevision_ = 0;
}

void smvk::VulkanResourceManager::ClearRayTracingTlas() {
    ClearRtMotion();
    rtBaseInstances_.clear();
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
    // CPU mesh copy. The façade waits for async uploads before this call.
    const Buffer* positions = buffers_.get(staticVertexFmtHeap.m_staticVertexPosBuffer);
    const Buffer* indices = buffers_.get(staticVertexFmtHeap.m_staticIndexBuffer);
    if (!positions || !indices || !positions->deviceAddress || !indices->deviceAddress)
        return false;

    const auto t_dedup = std::chrono::steady_clock::now();
    // Each unique indexed surface needs one BLAS. Transform-only copies
    // share that BLAS and become distinct TLAS instances.
    std::map<std::array<uint32_t, 8>, uint32_t> geometryIndex;
    std::vector<RayTracingInstance> uniqueGeometry, accepted;
    std::vector<uint32_t> blasForInstance;
    // The TLAS custom ID names the input slot, while the implicit instance
    // index addresses the dense material buffer. Store only a shifted suffix
    // if filtering opens holes. No allocation for already-valid scenes.
    std::vector<uint32_t> shiftedIds;
    // The renderer normally supplies only valid instances. Avoid repeatedly
    // relocating the material and transform payload on large worlds.
    if (input.size() <= 0x00ffffffu) {
        accepted.reserve(input.size());
        blasForInstance.reserve(input.size());
    }
    for (const RayTracingInstance& inst : input) {
        if (inst.baseVertex < 0 || inst.vertexCount < 3 ||
            inst.indexCount < 3 || (inst.indexCount % 3) != 0)
            continue;
        const uint64_t vertexEnd = (uint64_t(inst.baseVertex) + inst.vertexCount) * 12ull;
        const uint64_t indexEnd = (uint64_t(inst.firstIndex) + inst.indexCount) * 4ull;
        if (vertexEnd > positions->allocBytes || indexEnd > indices->allocBytes)
            continue;
        // A mesh shared by two materials has different opacity patterns.
        const std::array<uint32_t, 8> key{ inst.firstIndex, inst.indexCount,
            uint32_t(inst.baseVertex), inst.vertexCount, inst.opacityMode,
            inst.opacityTextureIndex, std::bit_cast<uint32_t>(inst.opacityFactor),
            std::bit_cast<uint32_t>(inst.opacityCutoff) };
        auto [it, added] = geometryIndex.try_emplace(key, uint32_t(uniqueGeometry.size()));
        if (added) uniqueGeometry.push_back(inst);
        const size_t ordinal = size_t(&inst - input.data());
        if (ordinal > 0x00ffffffu)
            return false;
        if (ordinal != accepted.size())
            shiftedIds.push_back(uint32_t(ordinal));
        accepted.push_back(inst);
        blasForInstance.push_back(it->second);
    }
    if (accepted.empty())
        return false;
    if (accepted.size() > 0x00ffffffu)
        return false;

    const auto t_idle = std::chrono::steady_clock::now();
    // Conservative synchronous update, necessary before rewriting the
    // single TLAS binding shared by all frame-in-flight descriptor sets.
    if (vkDeviceWaitIdle(device_) != VK_SUCCESS)
        return false;
    const auto t_layout = std::chrono::steady_clock::now();
    // Offsets alone are not identities: a retired page can be replaced
    // at the same offset. Snapshot once for TLAS and BLAS cache checks.
    const auto vertexRanges = staticVertexFmtHeap.m_staticVertexBlock.SnapshotAllocations();
    const auto indexRanges = staticVertexFmtHeap.m_staticIndexBlock.SnapshotAllocations();
    TlasLayout nextLayout;
    nextLayout.geometry.resize(uniqueGeometry.size());
    nextLayout.textureRevision = textureRevision;
    nextLayout.transforms.reserve(accepted.size());
    for (const auto& inst : accepted)
        nextLayout.transforms.push_back(inst.transform);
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

    nextLayout.blasForInstance = std::move(blasForInstance);
    const bool previousReady = rtWorldReady_ && rtTlas_.handle &&
        rtBlas_.size() == uniqueGeometry.size() &&
        std::all_of(rtBlas_.begin(), rtBlas_.end(),
            [](const RtAcceleration& as) { return as.handle != VK_NULL_HANDLE; });
    const auto decision = rtTlasMaintenance_.Plan(
        rtTlasLayout_, nextLayout, previousReady, allowTlasRefit);
    const bool refit = decision.Refit();
    std::vector<bool> reused(uniqueGeometry.size(), refit);
    size_t reusedCount = refit ? uniqueGeometry.size() : 0;
    const auto t_micromaps = std::chrono::steady_clock::now();
    if (refit) {
        ClearRtMotion();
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

    const auto t_materials = std::chrono::steady_clock::now();
    // Publish hit materials in TLAS order. Both ray-query shaders index
    // this table with CommittedInstanceIndex.
    {
        if (rtMaterial_.buffer != VK_NULL_HANDLE)
            vmaDestroyBuffer(m_allocator, rtMaterial_.buffer, rtMaterial_.allocation);
        rtMaterial_ = {};
        RtBuffer matBuf{};
        if (AllocRtBuffer(accepted.size() * 48ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true,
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

    const auto t_blasAlloc = std::chrono::steady_clock::now();
    // Size scratch for the largest individual build, including the TLAS.
    // Small BLAS can share that allocation at disjoint aligned offsets.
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
    VkDeviceSize scratchMax = 0;
    for (size_t i = 0; i < uniqueGeometry.size(); ++i) {
        if (reused[i]) continue;
        auto geo = getGeometry(uniqueGeometry[i]);
        attachOpacity(geo, i);
        auto bi = getInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geo);
        auto& sz = blasSizes[i];
        sz.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        uint32_t primitives = uniqueGeometry[i].indexCount / 3;
        vkGetAccelerationStructureBuildSizesKHR(device_,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &primitives, &sz);
        scratchMax = std::max(scratchMax, sz.buildScratchSize);
        if (!CreateRtAcceleration(sz.accelerationStructureSize,
                VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, rtBlas_[i])) {
            ClearRayTracingWorld();
            return false;
        }
    }

    const auto t_pack = std::chrono::steady_clock::now();
    std::vector<VkAccelerationStructureInstanceKHR> nativeInstances;
    nativeInstances.reserve(accepted.size());
    for (size_t i = 0; i < accepted.size(); ++i) {
        const auto blas = rtBlas_[nextLayout.blasForInstance[i]].handle;
        const auto firstShift = accepted.size() - shiftedIds.size();
        const auto ordinal = i < firstShift ? uint32_t(i) : shiftedIds[i - firstShift];
        nativeInstances.push_back(RayWorldInstance(device_, blas, ordinal,
                                                   accepted[i].transform));
    }

    const auto t_tlasAlloc = std::chrono::steady_clock::now();
    RtBuffer instanceBuffer{}, scratchBuffer{};
    auto fail = [&]() {
        DropRtBuffer(instanceBuffer);
        DropRtBuffer(scratchBuffer);
        ClearRayTracingWorld();
        return false;
    };
    const VkDeviceSize instancesBytes =
        VkDeviceSize(nativeInstances.size()) * sizeof(VkAccelerationStructureInstanceKHR);
    if (!AllocRtBuffer(instancesBytes + 16,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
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
    scratchMax = std::max(scratchMax,
        refit ? tlasSize.updateScratchSize : tlasSize.buildScratchSize);
    if (refit) {
        tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        tlasBuild.srcAccelerationStructure = rtTlas_.handle;
    } else if (!CreateRtAcceleration(tlasSize.accelerationStructureSize,
            VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, rtTlas_)) {
        return fail();
    }

    VkPhysicalDeviceAccelerationStructurePropertiesKHR props{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR };
    VkPhysicalDeviceProperties2 props2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props };
    vkGetPhysicalDeviceProperties2(physicalDevice_, &props2);
    const VkDeviceSize alignment =
        std::max<VkDeviceSize>(256, props.minAccelerationStructureScratchOffsetAlignment);
    if (!AllocRtBuffer(scratchMax + alignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               false, scratchBuffer))
        return fail();
    const VkDeviceAddress scratchAddress =
        (scratchBuffer.address + alignment - 1) / alignment * alignment;

    const auto t_record = std::chrono::steady_clock::now();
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
    // Each batch owns its geometry and range pointers through recording.
    // Keep the original BLAS order and retire the last batch before the
    // dependent TLAS, which reuses the full scratch allocation.
    smvk::detail::BlasBuildBatch batch{scratchMax, alignment};
    struct Build {
        VkAccelerationStructureGeometryKHR geometry;
        VkAccelerationStructureBuildRangeInfoKHR range;
    };
    std::array<Build, decltype(batch)::MaxBuilds> builds;
    std::array<VkAccelerationStructureBuildGeometryInfoKHR, decltype(batch)::MaxBuilds> infos;
    std::array<const VkAccelerationStructureBuildRangeInfoKHR*, decltype(batch)::MaxBuilds> ranges;
    uint32_t batches = 0;
    auto flush = [&]() {
        if (!batch.count) return;
        vkCmdBuildAccelerationStructuresKHR(cmd, batch.count, infos.data(), ranges.data());
        asBarrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        ++batches;
        batch.reset();
    };
    for (size_t i = 0; i < uniqueGeometry.size(); ++i) {
        if (reused[i]) continue;
        const auto bytes = blasSizes[i].buildScratchSize;
        uint64_t offset = 0;
        if (!batch.append(bytes, offset)) {
            flush();
            // The empty batch fits every individual build by construction.
            const bool fits = batch.append(bytes, offset);
            assert(fits);
            (void)fits;
        }
        const uint32_t j = batch.count - 1;
        auto& build = builds[j];
        build.geometry = getGeometry(uniqueGeometry[i]);
        attachOpacity(build.geometry, i);
        auto& bi = infos[j];
        bi = getInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &build.geometry);
        bi.dstAccelerationStructure = rtBlas_[i].handle;
        bi.scratchData.deviceAddress = scratchAddress + offset;
        build.range = {};
        build.range.primitiveCount = uniqueGeometry[i].indexCount / 3;
        ranges[j] = &build.range;
    }
    flush();
    tlasBuild.dstAccelerationStructure = rtTlas_.handle;
    tlasBuild.scratchData.deviceAddress = scratchAddress;
    VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
    tlasRange.primitiveCount = instanceCount;
    const VkAccelerationStructureBuildRangeInfoKHR* tlasRanges[] = { &tlasRange };
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tlasBuild, tlasRanges);
    asBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    const auto t_submit = std::chrono::steady_clock::now();
    m_submitter->submit(job);
    const auto t_wait = std::chrono::steady_clock::now();
    m_submitter->wait(job);
    const auto t_publish = std::chrono::steady_clock::now();
    DropRtBuffer(instanceBuffer);
    DropRtBuffer(scratchBuffer);

    // The synchronous build drained every flight.
    for (auto set : defaultDescriptorSets_)
        PublishRayWorld(device_, set, rtTlas_.handle);
    rtTlasSize_ = tlasSize.accelerationStructureSize;
    rtScratchSize_ = std::max(tlasSize.buildScratchSize, tlasSize.updateScratchSize);
    rtScratchAlignment_ = alignment;
    // Per-flight motion generates dense custom IDs. A compacted layout must
    // instead be republished, even if a later edit removes just the gaps.
    if (shiftedIds.empty())
        rtBaseInstances_ = std::move(accepted);
    else
        rtBaseInstances_.clear();
    rtTlasMaintenance_.Commit(decision);
    rtTlasLayout_ = std::move(nextLayout);
    rtWorldReady_ = true;
    const auto t_done = std::chrono::steady_clock::now();
    if (std::getenv("TOURMALINE_HITCH_LOG")) {
        const auto ms = [](auto a, auto b) {
            return std::chrono::duration<double, std::milli>(b - a).count();
        };
        std::fprintf(stderr, "[RayBuild] batches=%u scratch=%llu dedup=%.3f idle=%.3f "
                     "layout=%.3f micromaps=%.3f materials=%.3f blasAlloc=%.3f pack=%.3f "
                     "tlasAlloc=%.3f record=%.3f submit=%.3f wait=%.3f publish=%.3f total=%.3f\n",
                     batches, static_cast<unsigned long long>(scratchMax),
                     ms(t_dedup, t_idle),
                     ms(t_idle, t_layout),
                     ms(t_layout, t_micromaps),
                     ms(t_micromaps, t_materials),
                     ms(t_materials, t_blasAlloc),
                     ms(t_blasAlloc, t_pack),
                     ms(t_pack, t_tlasAlloc),
                     ms(t_tlasAlloc, t_record),
                     ms(t_record, t_submit),
                     ms(t_submit, t_wait),
                     ms(t_wait, t_publish),
                     ms(t_publish, t_done),
                     ms(t_dedup, t_done));
    }
    std::fprintf(stderr, "[RayShadows] BLAS=%zu built=%zu reused=%zu TLAS instances=%u "
        "mode=%s reason=%s moved=%llu motion_refits=%u\n",
        rtBlas_.size(), rtBlas_.size() - reusedCount, reusedCount, instanceCount,
        refit ? "update" : "build", TlasMaintenanceReasonName(decision.reason),
        static_cast<unsigned long long>(decision.moved), rtTlasMaintenance_.motionRefits);
    return true;
}

bool smvk::VulkanResourceManager::StageRayTracingTransforms(
    std::span<const RayTracingInstance> instances,
    uint64_t textureRevision) {
    if (!rtWorldReady_ || instances.empty() || instances.size() != rtBaseInstances_.size() ||
        !rtMaterial_.buffer ||
        (rtTlasLayout_.hasMasked && rtTlasLayout_.textureRevision != textureRevision))
        return false;

    // Require the exact hit table, opacity parameters and instance order.
    // The full build filters invalid inputs, so its accepted count must match.
    for (size_t i = 0; i < instances.size(); ++i)
        if (!SameRayTracingSurface(instances[i], rtBaseInstances_[i]))
            return false;

    const Buffer* pos = buffers_.get(staticVertexFmtHeap.m_staticVertexPosBuffer);
    const Buffer* idx = buffers_.get(staticVertexFmtHeap.m_staticIndexBuffer);
    if (!pos || !idx)
        return false;
    const auto vertices = staticVertexFmtHeap.m_staticVertexBlock.SnapshotAllocations();
    const auto indices = staticVertexFmtHeap.m_staticIndexBlock.SnapshotAllocations();
    for (const auto& k : rtTlasLayout_.geometry) {
        if (!k[8] || !k[9] || k[10] != pos->deviceAddress || k[11] != idx->deviceAddress ||
            k[8] != StaticHeapArena::FindAllocation(vertices, k[2], k[3]) ||
            k[9] != StaticHeapArena::FindAllocation(indices, k[0] * 4, k[1] * 4))
            return false;
    }

    if (!rtMotionRevision_) {
        const VkDeviceSize bytes =
            instances.size() * sizeof(VkAccelerationStructureInstanceKHR) + 16;
        for (auto& f : rtFlights_) {
            if (!CreateRtAcceleration(
                    rtTlasSize_, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, f.tlas) ||
                !AllocRtBuffer(bytes,
                               VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                               true,
                               f.instances) ||
                !f.instances.mapped ||
                !AllocRtBuffer(rtScratchSize_ + rtScratchAlignment_,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               false,
                               f.scratch)) {
                // No slot has been published yet. Leave the synchronous scene intact.
                ClearRtMotion();
                return false;
            }
            f.transforms.reserve(instances.size());
        }
        rtMotionTransforms_.resize(instances.size());
        std::fprintf(
            stderr,
            "[RayMotion] %zu flights, %zu instances, %llu bytes/flight (TLAS + scratch + input)\n",
            rtFlights_.size(),
            instances.size(),
            static_cast<unsigned long long>(rtTlasSize_ + rtScratchSize_ + rtScratchAlignment_ +
                                            bytes));
    }
    for (size_t i = 0; i < instances.size(); ++i)
        rtMotionTransforms_[i] = instances[i].transform;
    ++rtMotionRevision_;
    return true;
}

void smvk::VulkanResourceManager::RecordRayTracingMotion(VkCommandBuffer cmd, uint32_t flight) {
    auto& f = rtFlights_[flight];
    if (f.revision == rtMotionRevision_)
        return;
    const auto plan = f.maintenance.PlanMotion(f.transforms, rtMotionTransforms_);
    const bool first = !f.revision;
    f.revision = rtMotionRevision_;
    if (!first && plan.Refit() && !plan.moved)
        return;

    const auto pad = (16 - f.instances.address % 16) % 16;
    auto* out = static_cast<char*>(f.instances.mapped) + pad;
    for (size_t i = 0; i < rtMotionTransforms_.size(); ++i) {
        if (first) {
            const auto native = RayWorldInstance(device_,
                                                 rtBlas_[rtTlasLayout_.blasForInstance[i]].handle,
                                                 uint32_t(i),
                                                 rtMotionTransforms_[i]);
            std::memcpy(out, &native, sizeof(native));
        } else {
            static_assert(offsetof(VkAccelerationStructureInstanceKHR, transform) == 0);
            std::memcpy(out, rtMotionTransforms_[i].data(), sizeof(TlasTransform));
        }
        out += sizeof(VkAccelerationStructureInstanceKHR);
    }
    VK_CHECK(vmaFlushAllocation(m_allocator, f.instances.allocation, 0, VK_WHOLE_SIZE));

    // The flight fence protects the prior reads of this slot. Host writes
    // are published on submit. Make the previous AS writes visible to UPDATE
    // and the shared BLAS visible to both BUILD and UPDATE.
    auto barrier = [&](VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        memory.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        memory.dstStageMask = dstStage;
        memory.dstAccessMask = dstAccess;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &memory;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };
    barrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geo.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    geo.geometry.instances.data.deviceAddress = f.instances.address + pad;
    VkAccelerationStructureBuildGeometryInfoKHR build{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    build.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                  VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    build.mode = plan.Refit() ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                              : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    build.srcAccelerationStructure = plan.Refit() ? f.tlas.handle : VK_NULL_HANDLE;
    build.dstAccelerationStructure = f.tlas.handle;
    build.scratchData.deviceAddress =
        (f.scratch.address + rtScratchAlignment_ - 1) / rtScratchAlignment_ * rtScratchAlignment_;
    build.geometryCount = 1;
    build.pGeometries = &geo;
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = uint32_t(rtMotionTransforms_.size());
    const auto* ranges = &range;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &build, &ranges);
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    if (first)
        PublishRayWorld(device_, defaultDescriptorSets_[flight], f.tlas.handle);
    f.transforms = rtMotionTransforms_;
    f.maintenance.Commit(plan);
    if (first || rtMotionRevision_ % 600 == 0)
        std::fprintf(stderr,
                     "[RayMotion] flight=%u revision=%llu mode=%s moved=%llu\n",
                     flight,
                     static_cast<unsigned long long>(rtMotionRevision_),
                     TlasMaintenanceReasonName(plan.reason),
                     static_cast<unsigned long long>(plan.moved));
}
