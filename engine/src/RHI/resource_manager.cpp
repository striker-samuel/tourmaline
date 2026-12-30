// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "ray_texture_dependencies.h"
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/spirv_reflection.h>
#include <Engine/smvk.h>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "../Vulkan/detail/vulkan_impl.h"
#include "volk.h"
#include <SDL3/SDL_video.h>
#include <cstdlib>
#include <ktx.h>

namespace smvk {

// See header. Static-cached: the env is read once, matching the one-shot
// dump arm checks in the app (getenv present + atoi >= 0 = armed).
// Ships in all builds (debug views/dumps are dev tools, not stripped):
// the env gate is the only switch.
bool DebugImageDumpArmed() {
    static const bool armed = [] {
        const char* ssr = std::getenv("TOURMALINE_SSR_DUMP");
        const char* evsm = std::getenv("TOURMALINE_EVSM_DUMP");
        const char* fogTile = std::getenv("TOURMALINE_FOG_TILE_DUMP");
        const char* contact = std::getenv("TOURMALINE_CONTACT_SHADOWS_DUMP");
        const char* motion = std::getenv("TOURMALINE_MOTION_DUMP");
        return (ssr && std::atoi(ssr) >= 0) || (evsm && std::atoi(evsm) >= 0) ||
               (fogTile && std::atoi(fogTile) >= 0) || (contact && std::atoi(contact) >= 0) ||
               (motion != nullptr);
    }();
    return armed;
}

struct ResourceManager::Impl {
    std::atomic<uint64_t> textureBindingRevision{1};
    std::atomic<uint64_t> nonCubeTextureBindingRevision{1};
    std::atomic<uint64_t> rayTextureRevision{1};
    std::mutex rayTextureMutex;
    detail::RayTextureDependencies rayTextures;
    uint64_t rayTracingWorldRevision = 0;
    uint32_t TextureSlot(TextureHandle h) const {
        // A failed descriptor allocation may leave an empty sampled handle.
        const auto* t = vulkan.textures_.get(h);
        return t && !t->bindless.empty() ? t->bindless.index() : UINT32_MAX;
    }
    void BindingChanged(bool cube, uint32_t slot, bool stableMip = false) {
        if (!cube) {
            std::lock_guard lock(rayTextureMutex);
            if (rayTextures.invalidates(slot, stableMip))
                rayTextureRevision.fetch_add(1, std::memory_order_release);
            nonCubeTextureBindingRevision.fetch_add(1, std::memory_order_release);
        }
        textureBindingRevision.fetch_add(1, std::memory_order_release);
    }
    VulkanResourceManager vulkan;
    Impl(SDL_Window* w, bool useDiskPipelineCache)
        : vulkan({.useDiskPipelineCache = useDiskPipelineCache}, w) {}
    VulkanResourceManager* getVulkan() {
        return &vulkan;
    }
};

// Helpers to translate RHI -> Vk
static VkImageLayout toVkImageLayout(ImageLayout layout) {
    switch (layout) {
    case ImageLayout::Undefined:
        return VK_IMAGE_LAYOUT_UNDEFINED;
    case ImageLayout::General:
        return VK_IMAGE_LAYOUT_GENERAL;
    case ImageLayout::ColorAttachmentOptimal:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case ImageLayout::DepthStencilAttachmentOptimal:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    case ImageLayout::DepthStencilReadOnlyOptimal:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    case ImageLayout::DepthReadOnlyOptimal:
        return VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
    case ImageLayout::ShaderReadOnlyOptimal:
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case ImageLayout::TransferSrcOptimal:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case ImageLayout::TransferDstOptimal:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case ImageLayout::PresentSrc:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    default:
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}
static VkAccessFlags2 toVkAccess(AccessFlags access) {
    return static_cast<VkAccessFlags2>(static_cast<uint32_t>(access));
}

ResourceManager::ResourceManager(SDL_Window* window, bool useDiskPipelineCache)
    : impl_(std::make_unique<Impl>(window, useDiskPipelineCache)) {}
ResourceManager::~ResourceManager() = default;
ResourceManager::ResourceManager(ResourceManager&&) noexcept = default;
ResourceManager& ResourceManager::operator=(ResourceManager&&) noexcept = default;

Holder<ImageHandle> ResourceManager::CreateImage(const ImageCreateInfo& ci, const void* data) {
    auto h = impl_->vulkan.CreateImage(ci, data);
    ImageHandle raw = h.release();
    return Holder<ImageHandle>{this, raw};
}
Holder<ImageHandle> ResourceManager::TryCreateImage(const ImageCreateInfo& ci,
                                                    uint64_t maxBytes,
                                                    uint64_t& allocatedBytes) {
    auto h = impl_->vulkan.TryCreateImage(ci, maxBytes, allocatedBytes);
    return Holder<ImageHandle>{this, h.release()};
}
Holder<TextureHandle> ResourceManager::CreateTexture(const ImageCreateInfo& ci, const void* data) {
    auto h = impl_->vulkan.CreateTexture(ci, data);
    TextureHandle raw = h.release();
    if (raw.valid())
        impl_->BindingChanged(impl_->vulkan.IsCubemapTexture(raw), impl_->TextureSlot(raw));
    return Holder<TextureHandle>{this, raw};
}
Holder<TextureHandle> ResourceManager::CreateTexture(ktxTexture2& texture,
                                                     const char* debugName,
                                                     ImageCreateInfo imageCreateInfo) {
    auto h = impl_->vulkan.CreateTexture(texture, debugName, imageCreateInfo);
    TextureHandle raw = h.release();
    if (raw.valid())
        impl_->BindingChanged(impl_->vulkan.IsCubemapTexture(raw), impl_->TextureSlot(raw));
    return Holder<TextureHandle>{this, raw};
}
Holder<TextureHandle> ResourceManager::CreateStreamingTexture(ktxTexture2& texture,
                                                              uint32_t firstMip,
                                                              uint32_t mipCount,
                                                              const char* debugName,
                                                              ImageCreateInfo imageCreateInfo) {
    auto h = impl_->vulkan.CreateStreamingTexture(
        texture, firstMip, mipCount, debugName, imageCreateInfo);
    TextureHandle raw = h.release();
    if (raw.valid())
        impl_->BindingChanged(impl_->vulkan.IsCubemapTexture(raw), impl_->TextureSlot(raw));
    return Holder<TextureHandle>{this, raw};
}
void ResourceManager::RetargetStreamingTexture(TextureHandle handle,
                                               ktxTexture2& texture,
                                               uint32_t firstMip,
                                               uint32_t mipCount,
                                               const char* debugName) {
    StreamingTextureUpload upload;
    StreamingCopyBudget unlimited{UINT64_MAX, UINT64_MAX};
    StageStreamingTexture(handle, texture, firstMip, mipCount, debugName, upload, unlimited);
}
bool ResourceManager::StageStreamingTexture(TextureHandle handle,
                                            ktxTexture2& texture,
                                            uint32_t firstMip,
                                            uint32_t mipCount,
                                            const char* debugName,
                                            StreamingTextureUpload& upload,
                                            StreamingCopyBudget& budget) {
    const bool wasCube = impl_->vulkan.IsCubemapTexture(handle);
    if (!impl_->vulkan.StageStreamingTexture(
            handle, texture, firstMip, mipCount, debugName, upload, budget))
        return false;
    impl_->BindingChanged(
        wasCube && impl_->vulkan.IsCubemapTexture(handle), impl_->TextureSlot(handle), true);
    return true;
}
Holder<BindlessImageHandle> ResourceManager::CreateBindlessImage(ImageViewHandle viewHandle,
                                                                 ImageLayout readLayout) {
    VkImageLayout vkLayout = toVkImageLayout(readLayout);
    auto h = impl_->vulkan.CreateBindlessImage(viewHandle, vkLayout);
    BindlessImageHandle raw = h.release();
    return Holder<BindlessImageHandle>{this, raw};
}
Holder<ImageViewHandle> ResourceManager::CreateImageView(ImageHandle image,
                                                         const ImageViewCreateInfo& ci) {
    auto h = impl_->vulkan.CreateImageView(image, ci);
    ImageViewHandle raw = h.release();
    return Holder<ImageViewHandle>{this, raw};
}
void ResourceManager::SetImageViewVkView(ImageViewHandle handle, void* vkViewOpaque) {
    VkImageView v = reinterpret_cast<VkImageView>(vkViewOpaque);
    impl_->vulkan.SetImageViewVkView(handle, v);
}
ImageViewHandle ResourceManager::RecreateImageView(ImageViewHandle handle,
                                                   ImageHandle image,
                                                   const ImageViewCreateInfo& ci) {
    return impl_->vulkan.RecreateImageView(handle, image, ci);
}
ImageHandle ResourceManager::RecreateImage(ImageHandle handle,
                                           const ImageCreateInfo& ci,
                                           const void* data) {
    return impl_->vulkan.RecreateImage(handle, ci, data);
}
Holder<BufferHandle> ResourceManager::CreateBuffer(size_t size,
                                                   BufferType bufferType,
                                                   const char* debugName) {
    auto h = impl_->vulkan.CreateBuffer(static_cast<VkDeviceSize>(size), bufferType, debugName);
    BufferHandle raw = h.release();
    return Holder<BufferHandle>{this, raw};
}
Holder<BufferHandle> ResourceManager::CreateReadbackStorage(size_t size, const char* debugName) {
    auto h = impl_->vulkan.CreateBuffer(static_cast<VkDeviceSize>(size),
                                        BufferType_Storage,
                                        debugName,
                                        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
    return Holder<BufferHandle>{this, h.release()};
}
Holder<BufferHandle> ResourceManager::CreateGpuSceneBuffer(size_t size, const char* debugName) {
    auto h = impl_->vulkan.CreateBuffer(
        static_cast<VkDeviceSize>(size), BufferType_Storage, debugName, 0, true);
    BufferHandle raw = h.release();
    return Holder<BufferHandle>{this, raw};
}
Holder<ShaderModuleHandle> ResourceManager::CreateShaderModule(std::vector<char> code,
                                                               const char* debugName) {
    auto h = impl_->vulkan.CreateShaderModule(std::move(code), debugName);
    ShaderModuleHandle raw = h.release();
    return Holder<ShaderModuleHandle>{this, raw};
}
std::span<const char> ResourceManager::GetShaderModuleCode(ShaderModuleHandle handle) const {
    return impl_->vulkan.GetShaderModuleCode(handle);
}
SpirvReflection ResourceManager::ReflectShaderModule(ShaderModuleHandle handle) const {
    return impl_->vulkan.ReflectShaderModule(handle);
}
std::vector<PushConstantRange> ResourceManager::ReflectProgramPushConstants(
    const ShaderProgram& program) const {
    std::vector<std::vector<PushConstantRange>> perModule;
    perModule.reserve(program.shaderCount);
    for (size_t i = 0; i < program.shaderCount; ++i) {
        auto refl = impl_->vulkan.ReflectShaderModule(program.shaders[i].module);
        if (refl.valid && !refl.pushConstants.empty())
            perModule.push_back(std::move(refl.pushConstants));
    }
    return MergePushConstantRanges(perModule);
}
Holder<DescriptorPoolHandle> ResourceManager::CreateDescriptorPool(
    const std::vector<std::pair<uint32_t, uint32_t>>& poolSizes,
    const char* debugName) {
    std::vector<VkDescriptorPoolSize> vkSizes;
    vkSizes.reserve(poolSizes.size());
    for (auto& p : poolSizes)
        vkSizes.push_back({static_cast<VkDescriptorType>(p.first), p.second});
    auto h = impl_->vulkan.CreateDescriptorPool(vkSizes, debugName);
    DescriptorPoolHandle raw = h.release();
    return Holder<DescriptorPoolHandle>{this, raw};
}
bool ResourceManager::ReadRetiredBuffer(BufferHandle handle, void* dst, size_t size) {
    if (handle.empty() || !dst || !size)
        return false;
    auto& device = impl_->vulkan;
    auto buffer = device.buffers_.get(handle);
    if (!buffer || !buffer->isMappable() || size > buffer->size)
        return false;
    auto src = device.MapBuffer(handle);
    if (!src)
        return false;
    device.InvalidateStagingRange(handle, 0, size);
    std::memcpy(dst, src, size);
    device.UnmapBuffer(handle);
    return true;
}
void* ResourceManager::MapBuffer(BufferHandle handle) {
    return impl_->vulkan.MapBuffer(handle);
}
void ResourceManager::UnmapBuffer(BufferHandle handle) {
    impl_->vulkan.UnmapBuffer(handle);
}
UploadRequest ResourceManager::RequestBufferUpload(BufferHandle dst,
                                                   const void* data,
                                                   size_t bytes,
                                                   PipelineStage stages,
                                                   AccessFlags access,
                                                   size_t dstOffset) {
    return impl_->vulkan.RequestBufferUpload(
        dst, data, bytes, ToVkStage(stages), toVkAccess(access), dstOffset);
}
UploadStatus ResourceManager::PollUpload(UploadTicket ticket) const noexcept {
    return impl_->vulkan.PollUpload(ticket);
}
void ResourceManager::UploadDataToBuffer(BufferHandle buffer,
                                         const void* data,
                                         size_t dataSize,
                                         PipelineStage dstStages,
                                         AccessFlags dstAccess,
                                         size_t src_offset,
                                         size_t dest_offset) {
    VkPipelineStageFlags2 vkStage = ToVkStage(dstStages);
    VkAccessFlags2 vkAccess = toVkAccess(dstAccess);
    impl_->vulkan.UploadDataToBuffer(
        buffer, data, dataSize, vkStage, vkAccess, src_offset, dest_offset);
}
bool ResourceManager::BulkCopyBuffer(BufferHandle dst,
                                     const void* content,
                                     std::span<const BufferBulkCopy> copies,
                                     PipelineStage dstStages,
                                     AccessFlags dstAccess) {
    VkPipelineStageFlags2 vkStage = ToVkStage(dstStages);
    VkAccessFlags2 vkAccess = toVkAccess(dstAccess);
    return impl_->vulkan.BulkCopyBuffer(dst, content, copies, vkStage, vkAccess);
}
bool ResourceManager::DownloadDataFromBuffer(BufferHandle src,
                                             void* out,
                                             size_t size,
                                             size_t srcOffset) {
    return impl_->vulkan.DownloadDataFromBuffer(src, out, size, srcOffset);
}
bool ResourceManager::DownloadDataFromBuffers(std::span<const BufferDownload> downloads) {
    return impl_->vulkan.DownloadDataFromBuffers(downloads);
}
uint64_t ResourceManager::SubmitAsyncDownloadDataFromBuffers(
    std::span<const BufferDownload> downloads) {
    return impl_->vulkan.SubmitAsyncDownloadDataFromBuffers(downloads);
}
bool ResourceManager::PollAsyncDownloadDataFromBuffers(uint64_t ticket,
                                                       std::span<const BufferDownload> downloads) {
    return impl_->vulkan.PollAsyncDownloadDataFromBuffers(ticket, downloads);
}
bool ResourceManager::HasAsyncDownloadInFlight() const {
    return impl_->vulkan.HasAsyncDownloadInFlight();
}
bool ResourceManager::DownloadDataFromImage(ImageHandle src,
                                            ImageLayout currentLayout,
                                            void* out,
                                            size_t size) {
    return impl_->vulkan.DownloadDataFromImage(src, currentLayout, out, size);
}
bool ResourceManager::DownloadImageRegion(ImageHandle src,
                                          ImageLayout currentLayout,
                                          const ImageRegion3D& region,
                                          std::span<uint8_t> out) {
    return impl_->vulkan.DownloadDataFromImage(src, currentLayout, out.data(), out.size(), &region);
}
uint64_t ResourceManager::SubmitDepthPixelDownload(ImageHandle src,
                                                   ImageLayout currentLayout,
                                                   uint32_t x,
                                                   uint32_t y) {
    return impl_->vulkan.SubmitDepthPixelDownload(src, currentLayout, x, y);
}
bool ResourceManager::PollDepthPixelDownload(uint64_t ticket, float& depth) {
    return impl_->vulkan.PollDepthPixelDownload(ticket, depth);
}
bool ResourceManager::RecordSnapshotImageCopy(void* nativeCmd,
                                              ImageHandle src,
                                              BufferHandle dst,
                                              uint64_t dstOffset,
                                              Extent2D extent) {
    // Forwarding seam (#148): the engine's scoped snapshot pass records
    // into the rendergraph's command buffer through the public facade -
    // never a detail-header include from renderer code.
    return impl_->vulkan.RecordSnapshotImageCopy(
        nativeCmd, src, dst, static_cast<VkDeviceSize>(dstOffset), extent);
}
void ResourceManager::UploadDataToImage2D(const Image& image,
                                          const void* data,
                                          PipelineStage dstStages,
                                          AccessFlags dstAccess,
                                          size_t src_offset) {
    VkPipelineStageFlags2 vkStage = ToVkStage(dstStages);
    VkAccessFlags2 vkAccess = toVkAccess(dstAccess);
    impl_->vulkan.UploadDataToImage2D(image, data, vkStage, vkAccess, src_offset);
}
void ResourceManager::UploadDataToImage3DRegion(ImageHandle image,
                                                const ImageRegion3D& region,
                                                const void* data,
                                                size_t dataSize,
                                                PipelineStage dstStages,
                                                AccessFlags dstAccess) {
    VkPipelineStageFlags2 vkStage = ToVkStage(dstStages);
    VkAccessFlags2 vkAccess = toVkAccess(dstAccess);
    impl_->vulkan.UploadDataToImage3DRegion(image, region, data, dataSize, vkStage, vkAccess);
}
void ResourceManager::UploadDataToImage3DRegions(ImageHandle image,
                                                 const ImageRegionCopy3D* copies,
                                                 size_t copyCount,
                                                 const void* blob,
                                                 size_t blobBytes,
                                                 PipelineStage dstStages,
                                                 AccessFlags dstAccess) {
    VkPipelineStageFlags2 vkStage = ToVkStage(dstStages);
    VkAccessFlags2 vkAccess = toVkAccess(dstAccess);
    impl_->vulkan.UploadDataToImage3DRegions(
        image, copies, copyCount, blob, blobBytes, vkStage, vkAccess);
}
uint32_t ResourceManager::UpdateTexture(Holder<TextureHandle>& holder,
                                        const ImageCreateInfo& ci,
                                        const void* data) {
    // Recreate-based content refresh (see resource_manager.h): create the
    // fresh texture FIRST (the old record stays alive through the call),
    // reseat the holder (releases the old — its pool generation bumps, the
    // staleness detection the contract documents), then return the fresh
    // bindless index.
    Holder<TextureHandle> tex = CreateTexture(ci, data);
    if (tex.empty())
        return UINT32_MAX;
    const uint32_t slot = GetTextureBindlessIndex(tex);
    if (slot == UINT32_MAX)
        return UINT32_MAX; // tex releases here; the old holder stays valid
    holder = std::move(tex);
    return slot;
}
void ResourceManager::UpdateDescriptors(uint32_t frameIndex) {
    impl_->vulkan.UpdateDescriptors(frameIndex);
}
uint32_t ResourceManager::GetBindlessIndex(BindlessImageHandle handle) const {
    return impl_->vulkan.GetBindlessIndex(handle);
}
uint64_t ResourceManager::TextureBindingRevision() const noexcept {
    return impl_->textureBindingRevision.load(std::memory_order_acquire);
}
uint64_t ResourceManager::NonCubeTextureBindingRevision() const noexcept {
    return impl_->nonCubeTextureBindingRevision.load(std::memory_order_acquire);
}
uint64_t ResourceManager::RayTracingTextureRevision() const noexcept {
    return impl_->rayTextureRevision.load(std::memory_order_acquire);
}
uint32_t ResourceManager::GetTextureBindlessIndex(TextureHandle handle) const {
    return impl_->vulkan.GetTextureBindlessIndex(handle);
}
std::vector<TextureInfo> ResourceManager::ListTextureInfos() {
    return impl_->vulkan.ListTextureInfos();
}
bool ResourceManager::IsCubemapTexture(TextureHandle handle) const {
    return impl_->vulkan.IsCubemapTexture(handle);
}
uint32_t ResourceManager::GetTextureArrayLayers(TextureHandle handle) const {
    return impl_->vulkan.GetTextureArrayLayers(handle);
}
ImageHandle ResourceManager::GetTextureImageHandle(TextureHandle handle) const {
    return impl_->vulkan.GetTextureImageHandle(handle);
}
// Target heap (design A) facade forwarders - see resource_manager.h's
// contract block.
Holder<ImageHandle> ResourceManager::CreateHeapImage(const ImageCreateInfo& ci) {
    return impl_->vulkan.CreateHeapImage(ci);
}
Holder<TargetHeapClaimHandle> ResourceManager::ClaimTargetHeapRange(ImageHandle image,
                                                                    TargetPhase firstPhase,
                                                                    TargetPhase lastPhase) {
    return impl_->vulkan.ClaimTargetHeapRange(image, firstPhase, lastPhase);
}
void ResourceManager::ReleaseTargetHeapClaim(TargetHeapClaimHandle claim) {
    impl_->vulkan.ReleaseTargetHeapClaim(claim);
}
uint32_t ResourceManager::GetTextureCubemapSize(TextureHandle handle) const {
    return impl_->vulkan.GetTextureCubemapSize(handle);
}
uint32_t ResourceManager::GetTextureMipLevels(TextureHandle handle) const {
    return impl_->vulkan.GetTextureMipLevels(handle);
}
const void* ResourceManager::GetTextureVkImageView(TextureHandle handle) const {
    return impl_->vulkan.GetTextureVkImageView(handle);
}
const void* ResourceManager::GetImageViewVkImageView(ImageViewHandle handle) const {
    return impl_->vulkan.GetImageViewVkImageView(handle);
}
const void* ResourceManager::GetVkSamplerOpaque(uint32_t samplerIndex) const {
    return impl_->vulkan.GetVkSamplerOpaque(samplerIndex);
}
uint32_t ResourceManager::GetOrCreateSampler(const SamplerCreateInfo& ci) {
    return impl_->vulkan.GetOrCreateSampler(ci);
}
uint32_t ResourceManager::GetSamplerCount() const {
    return impl_->vulkan.GetSamplerCount();
}
bool ResourceManager::RecreateSampler(uint32_t index, const SamplerCreateInfo& ci) {
    return impl_->vulkan.RecreateSampler(index, ci);
}
std::vector<GpuMemoryHeap> ResourceManager::GetGpuMemoryInfo() const {
    if (!impl_)
        return {};
    return impl_->vulkan.GetGpuMemoryInfo();
}
UploadRingMemory ResourceManager::GetUploadRingMemory() const {
    const auto* streamer = impl_ ? impl_->vulkan.GetStreamer() : nullptr;
    return streamer ? streamer->ringMemory() : UploadRingMemory{};
}
GpuMemoryWarningResult ResourceManager::PollGpuMemoryWarning(double elapsedSeconds) {
    GpuMemoryPressureSample sample{};
    for (const auto& heap : GetGpuMemoryInfo()) {
        if (heap.deviceLocal) {
            sample.localUsageBytes += heap.usageBytes;
            sample.localBudgetBytes += heap.budgetBytes;
        } else {
            sample.nonlocalAvailable = true;
            sample.nonlocalUsageBytes += heap.usageBytes;
        }
    }
    return gpuMemorySpillDetector_.Update(sample, elapsedSeconds);
}
std::array<uint64_t, kMemoryCategoryCount> ResourceManager::GetMemoryLedger() {
    if (!impl_)
        return {};
    return impl_->vulkan.GetMemoryLedger();
}
std::vector<MemoryAllocInfo> ResourceManager::GetMemoryAllocInfos() {
    if (!impl_)
        return {};
    return impl_->vulkan.GetMemoryAllocInfos();
}
bool ResourceManager::SupportsMSAA2x() {
    if (!impl_ || !impl_->vulkan.core_)
        return false;
    const auto& props = impl_->vulkan.core_->GetPhysicalDeviceProperties().properties;
    constexpr VkSampleCountFlags want = VK_SAMPLE_COUNT_2_BIT;
    return (props.limits.framebufferColorSampleCounts & want) != 0 &&
           (props.limits.framebufferDepthSampleCounts & want) != 0;
}
bool ResourceManager::SupportsEvsm() {
    if (!impl_ || !impl_->vulkan.core_)
        return false;
    VkPhysicalDevice phys = smvk::GetVkPhysicalDevice();
    if (phys == VK_NULL_HANDLE)
        return false;
    // RGBA32F as 2x MSAA color attachment, sampled + storage (blur).
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageFormatProperties props{};
    VkResult r = vkGetPhysicalDeviceImageFormatProperties(phys,
                                                          VK_FORMAT_R32G32B32A32_SFLOAT,
                                                          VK_IMAGE_TYPE_2D,
                                                          VK_IMAGE_TILING_OPTIMAL,
                                                          usage,
                                                          0,
                                                          &props);
    if (r != VK_SUCCESS)
        return false;
    if ((props.sampleCounts & VK_SAMPLE_COUNT_2_BIT) == 0)
        return false;
    // Single-sample RGBA32F must also serve as resolve dest + storage +
    // transfer-src target (dump readback).
    r = vkGetPhysicalDeviceImageFormatProperties(phys,
                                                 VK_FORMAT_R32G32B32A32_SFLOAT,
                                                 VK_IMAGE_TYPE_2D,
                                                 VK_IMAGE_TILING_OPTIMAL,
                                                 usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                 0,
                                                 &props);
    if (r != VK_SUCCESS)
        return false;
    return SupportsFilteredRgba32fStorage();
}
bool ResourceManager::SupportsFilteredRgba32fStorage() const {
    if (!impl_ || !impl_->vulkan.core_)
        return false;
    VkPhysicalDevice phys = smvk::GetVkPhysicalDevice();
    if (phys == VK_NULL_HANDLE)
        return false;
    // Storage support alone does not guarantee a legal linear sampler.
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
    constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (fp.optimalTilingFeatures & required) == required;
}
bool ResourceManager::SupportsFragmentQuadBallot() const {
    if (!impl_ || !impl_->vulkan.core_)
        return false;
    VkPhysicalDevice phys = smvk::GetVkPhysicalDevice();
    if (phys == VK_NULL_HANDLE)
        return false;
    VkPhysicalDeviceSubgroupProperties subgroup{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup};
    vkGetPhysicalDeviceProperties2(phys, &props);
    constexpr VkSubgroupFeatureFlags required = VK_SUBGROUP_FEATURE_BASIC_BIT |
                                                VK_SUBGROUP_FEATURE_BALLOT_BIT |
                                                VK_SUBGROUP_FEATURE_QUAD_BIT;
    return (subgroup.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) != 0 &&
           (subgroup.supportedOperations & required) == required && subgroup.subgroupSize >= 4 &&
           subgroup.subgroupSize <= 128;
}
bool ResourceManager::SupportsBc6h3DSampling() {
    if (!impl_ || !impl_->vulkan.core_)
        return false;
    VkPhysicalDevice phys = smvk::GetVkPhysicalDevice();
    if (phys == VK_NULL_HANDLE)
        return false;
    // The dense GI layers are block-compressed ImageType 3D uploads that
    // the lit shaders trilinear-filter. Query the EXACT configuration
    // (format + image type + tiling + usage), then the linear-filter
    // feature bit — BC6H 2D support proves nothing about 3D on a given
    // driver (the SupportsEvsm lesson: capability, not convention).
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageFormatProperties props{};
    if (vkGetPhysicalDeviceImageFormatProperties(phys,
                                                 VK_FORMAT_BC6H_UFLOAT_BLOCK,
                                                 VK_IMAGE_TYPE_3D,
                                                 VK_IMAGE_TILING_OPTIMAL,
                                                 usage,
                                                 0,
                                                 &props) != VK_SUCCESS)
        return false;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_BC6H_UFLOAT_BLOCK, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
}
bool ResourceManager::HasDedicatedComputeQueue() {
    return smvk::HasDedicatedComputeQueue();
}
uint32_t ResourceManager::GetComputeQueueFamily() {
    return smvk::GetVkComputeQueueFamily();
}
uint32_t ResourceManager::GetGraphicsQueueFamily() {
    return smvk::GetVkGraphicsQueueFamily();
}
bool ResourceManager::NeedsProjectionYFlip() const {
    // Vulkan's NDC Y axis points DOWN the framebuffer (top-left origin,
    // +Y down); the engine's proj[1][1] *= -1 compensates the
    // GL-convention projection math. Y-up backends (D3D12) must NOT apply
    // it — the mirror inverts both the image and the screen-space winding.
    return true;
}
void ResourceManager::FlushUploads() {
    impl_->vulkan.FlushUploads();
}
void ResourceManager::FlushUploadsLocal() {
    impl_->vulkan.FlushUploadsLocal();
}
ResourceManager::UploadFence ResourceManager::FlushUploadsTracked() {
    FlushUploadsLocal();
    auto& vk = impl_->vulkan;
    // submit() advances its timeline under the same mutex used by
    // nextSignalPoint(). Snapshot only submissions which already exist.
    const auto last = [](const Submitter* queue) -> uint64_t {
        return queue ? queue->nextSignalPoint().value - 1 : 0;
    };
    return {last(vk.GetTransferSubmitter()), last(vk.GetGraphicsSubmitter())};
}

bool ResourceManager::UploadsRetired(UploadFence point) const {
    auto& vk = impl_->vulkan;
    const auto done = [&](const Submitter* queue, uint64_t value) {
        if (!value)
            return true;
        uint64_t completed = 0;
        return vkGetSemaphoreCounterValue(vk.VkDeviceHandle(),
                                          queue->nextSignalPoint().semaphore,
                                          &completed) == VK_SUCCESS &&
               completed >= value;
    };
    return done(vk.GetTransferSubmitter(), point.transfer) &&
           done(vk.GetGraphicsSubmitter(), point.graphics);
}

bool ResourceManager::SupportsRayQueries() const {
    return impl_->vulkan.SupportsRayQueries();
}
bool ResourceManager::SupportsOpacityMicromaps() const {
    return impl_->vulkan.SupportsOpacityMicromaps();
}
bool ResourceManager::BuildRayTracingWorld(std::span<const RayTracingInstance> instances,
                                           bool allowTlasRefit) {
    if (!SupportsRayQueries())
        return false;
    // The build reads the static monoblocks, which may still be uploading.
    impl_->vulkan.WaitForUploads();
    ++impl_->rayTracingWorldRevision;
    detail::RayTextureDependencies inputs;
    for (const auto& inst : instances)
        inputs.include(inst);
    {
        std::lock_guard lock(impl_->rayTextureMutex);
        impl_->rayTextures = inputs;
    }
    return impl_->vulkan.BuildRayTracingWorld(
        instances, allowTlasRefit, RayTracingTextureRevision());
}
bool ResourceManager::StageRayTracingTransforms(std::span<const RayTracingInstance> instances) {
    // No geometry uploads or descriptor replacements in this path.
    if (!impl_->vulkan.StageRayTracingTransforms(instances, RayTracingTextureRevision()))
        return false;
    ++impl_->rayTracingWorldRevision;
    return true;
}
uint64_t ResourceManager::RayTracingMaterialAddress() const {
    return impl_->vulkan.RayTracingMaterialAddress();
}
bool ResourceManager::RayTracingWorldReady() const {
    return impl_->vulkan.RayTracingWorldReady();
}
uint64_t ResourceManager::RayTracingWorldRevision() const {
    return impl_->rayTracingWorldRevision;
}
void ResourceManager::ClearRayTracingWorld() {
    ++impl_->rayTracingWorldRevision;
    {
        std::lock_guard lock(impl_->rayTextureMutex);
        impl_->rayTextures = {};
    }
    impl_->vulkan.ClearRayTracingWorld();
}
void ResourceManager::WaitForUploads() {
    impl_->vulkan.WaitForUploads();
}
void ResourceManager::WaitForUploadsLocal() {
    impl_->vulkan.WaitForUploadsLocal();
}
uint64_t ResourceManager::GetBufferDeviceAddress(BufferHandle handle) const {
    auto* buf = impl_->vulkan.buffers_.get(handle);
    if (!buf)
        return 0;
    return buf->deviceAddress;
}
void ResourceManager::AddDeferredTask(std::packaged_task<void()>&& task,
                                      uint32_t handleIndex,
                                      uint32_t handleGen) {
    CommandSubmitHandle h{nullptr, handleIndex, handleGen};
    impl_->vulkan.AddDeferredTask(std::move(task), h);
}
void ResourceManager::ProcessDeferredTasks() {
    impl_->vulkan.ProcessDeferrredTasks();
}
void ResourceManager::DeferDestroyTask(std::packaged_task<void()>&& task) {
    // The retire-ordered key (all graphics work so far) — see the header
    // contract; the static-heap range frees ride it (cluster.cpp).
    impl_->vulkan.DeferDestroy(std::move(task));
}

void ResourceManager::DestroyImage(ImageHandle h) {
    destroy(&impl_->vulkan, h);
}
void ResourceManager::DestroyImageView(ImageViewHandle h) {
    destroy(&impl_->vulkan, h);
}
void ResourceManager::DestroyBuffer(BufferHandle h) {
    destroy(&impl_->vulkan, h);
}
void ResourceManager::DestroyTexture(TextureHandle h) {
    if (h.empty())
        return;
    const bool cube = impl_->vulkan.IsCubemapTexture(h);
    const auto slot = impl_->TextureSlot(h);
    destroy(&impl_->vulkan, h);
    impl_->BindingChanged(cube, slot);
}
void ResourceManager::DestroyBindlessImage(BindlessImageHandle h) {
    destroy(&impl_->vulkan, h);
}
void ResourceManager::DestroySampler(SamplerHandle h) {
    destroy(&impl_->vulkan, h);
}
void ResourceManager::DestroyDescriptorPool(DescriptorPoolHandle h) {
    destroy(&impl_->vulkan, h);
}
void ResourceManager::DestroyShaderModule(ShaderModuleHandle h) {
    destroy(&impl_->vulkan, h);
}
void* ResourceManager::GetVulkanOpaque() {
    return &impl_->vulkan;
}
const void* ResourceManager::GetVulkanOpaque() const {
    return &impl_->vulkan;
}

} // namespace smvk
