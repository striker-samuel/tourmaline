// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/App/world_page.h>
#include <Engine/Profile/profile.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Utils/ktx_error_texture.h>
#include <Engine/smvk.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>

#include "ktx.h"
#include "ktx_initial_tail.h"
#include <Engine/Asset/ktx_decode.h> // IsKtx2Magic (fail-closed KTX2 magic gate)

// Lives in tour (ENGINE-OWNED policy; the header carries the smvk
// compat aliases). The RHI names it builds on are qualified here:
// the old enclosing-smvk lookup does not exist from namespace tour.

namespace tour {

// A Zstd KTX can cost tens of milliseconds to inflate, even for a tiny
// mip tail. Each of two workers owns its decoded KTX through destruction.
// Only the render thread touches the continuation and the GPU handles.
struct TextureStreamer::Decodes {
    struct Result {
        streaming::KtxImage texture;
        KTX_error_code status = KTX_SUCCESS;
        double decodeMs = 0;
    };
    struct Job {
        // Decode and Release belong to the worker. Ready loans the KTX
        // exclusively to the renderer across as many frames as staging needs.
        // Only unregister and teardown wait for work on the calling thread.
        enum class Phase { Idle, Decode, Ready, Release, Stop };
        std::atomic<Phase> phase{Phase::Idle};
        const ktx_uint8_t* data = nullptr;
        ktx_size_t size = 0;
        Result decoded;
        uint64_t key = 0;
        uint32_t lastWanted = 0;
        uint32_t target = 0;
        smvk::StreamingTextureUpload upload;
        std::thread worker;

        void signal(Phase next) {
            phase.store(next);
            phase.notify_all();
        }
        void run() {
            for (;;) {
                phase.wait(Phase::Idle);
                if (phase.load() == Phase::Stop)
                    return;
                const auto start = std::chrono::steady_clock::now();
                ktxTexture2* texture = nullptr;
                decoded.status = ktxTexture2_CreateFromMemory(
                    data, size, KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &texture);
                decoded.texture.reset(texture);
                decoded.decodeMs = std::chrono::duration<double, std::milli>(
                                       std::chrono::steady_clock::now() - start)
                                       .count();
                signal(Phase::Ready);
                phase.wait(Phase::Ready);
                decoded.texture.reset();
                signal(Phase::Idle);
            }
        }
        void retire() {
            upload = {};
            signal(Phase::Release);
        }
        ~Job() {
            if (!worker.joinable())
                return;
            phase.wait(Phase::Decode);
            if (phase.load() == Phase::Ready)
                retire();
            phase.wait(Phase::Release);
            signal(Phase::Stop);
            worker.join();
        }
    };
    std::array<Job, 2> jobs;
    smvk::StreamingCopyBudget budget;
    uint32_t budgetFrame = 0;
    void beginFrame(uint32_t frame, uint64_t limit) {
        if (budgetFrame != frame || budget.limit != limit) {
            budgetFrame = frame;
            budget = {limit, limit};
        }
    }

    Job* poll(const Entry& entry, uint32_t frame) {
        const auto key = EntryKey(entry.handle);
        Job* freeSlot = nullptr;
        for (auto& job : jobs) {
            const auto phase = job.phase.load();
            if (phase == Job::Phase::Idle) {
                freeSlot = &job;
            } else if (phase != Job::Phase::Release && job.key == key) {
                job.lastWanted = frame;
                return phase == Job::Phase::Ready ? &job : nullptr;
            }
        }
        if (!freeSlot)
            return nullptr;
        if (!freeSlot->worker.joinable())
            freeSlot->worker = std::thread(&Job::run, freeSlot);
        freeSlot->key = key;
        freeSlot->lastWanted = frame;
        freeSlot->data = static_cast<const ktx_uint8_t*>(entry.payloadData);
        freeSlot->size = static_cast<ktx_size_t>(entry.payloadSize);
        freeSlot->signal(Job::Phase::Decode);
        return nullptr;
    }

    void discardUnused(uint32_t frame) {
        // A camera cut, a new budget or a cancelled warmup can remove a
        // request. Drop the result without uploading or waiting on the worker.
        for (auto& job : jobs)
            if (job.phase.load() == Job::Phase::Ready && frame - job.lastWanted > 1u)
                job.retire();
    }

    void forget(uint64_t key) {
        // Unregister ends the payload lifetime. This is the one place
        // outside teardown where we have to join an active reader.
        for (auto& job : jobs)
            if (job.key == key) {
                job.phase.wait(Job::Phase::Decode);
                if (job.phase.load() == Job::Phase::Ready)
                    job.retire();
            }
    }
};

// One registry per streamer. Pages borrow it weakly so a worker can discard
// an unpublished page without a renderer pointer or a per-image callback.
struct TextureStreamRegistry {
    std::mutex mutex;
    std::unordered_map<uint64_t, TextureStreamer::Entry> entries;
    uint64_t slotMetaEpoch = 1;
    // Mutations already hold mutex. The page cache samples these hints without
    // waiting for an upload or scanning the texture table on the render thread.
    std::atomic<uint64_t> resident{0};
    std::atomic<uint64_t> reserve{0};
    std::atomic<bool> allocationMiss{false};

    void publish(TextureStreamer::Entry& e, uint32_t base) {
        const auto oldBytes = e.tails.bytes[e.residentBase];
        e.residentBase = base;
        resident.fetch_add(e.tails.bytes[base] - oldBytes, std::memory_order_relaxed);
    }
    void add(uint64_t key, TextureStreamer::Entry&& e) {
        const auto bytes = e.tails.bytes[e.residentBase];
        if (entries.emplace(key, std::move(e)).second) {
            resident.fetch_add(bytes, std::memory_order_relaxed);
            ++slotMetaEpoch;
        }
    }
    std::unique_ptr<TextureStreamer::Decodes> decodes =
        std::make_unique<TextureStreamer::Decodes>();

    // Caller holds mutex. Different generations may recycle the same slot.
    void remove(smvk::TextureHandle handle, const void* source = nullptr) {
        const auto it = entries.find(TextureStreamer::EntryKey(handle));
        if (it == entries.end() || (source && source != it->second.payloadData))
            return;
        decodes->forget(it->first);
        resident.fetch_sub(it->second.tails.bytes[it->second.residentBase],
                           std::memory_order_relaxed);
        entries.erase(it);
        ++slotMetaEpoch;
    }
};

TextureStreamer::TextureStreamer(smvk::ResourceManager& ctx, TextureStreamerConfig config)
    : ctx_(ctx), config_(config), registry_(std::make_shared<TextureStreamRegistry>()) {}

TextureStreamer::~TextureStreamer() {
    // Join decoders while page teardown can still acquire the registry and
    // wait on this lock. Waiting until the last strong reference is too late.
    std::lock_guard lock(registry_->mutex);
    registry_->decodes.reset();
    registry_->entries.clear();
}

void TextureStreamer::TrackPage(WorldPage& page) {
    if (auto old = page.textureStreams_.lock(); old && old != registry_)
        throw std::logic_error("A page cannot borrow textures from two live streamers");
    page.textureStreams_ = registry_;
}

void WorldPage::UnregisterStreamedTexture(smvk::TextureHandle handle) {
    if (auto streams = textureStreams_.lock()) {
        std::lock_guard lock(streams->mutex);
        streams->remove(handle);
    }
}

void WorldPage::UnregisterStreamedTextures(const void* source) {
    if (auto streams = textureStreams_.lock()) {
        std::lock_guard lock(streams->mutex);
        textures.forEach([&](const auto& holder) { streams->remove(holder, source); });
    }
}

uint64_t TextureStreamer::EstimateResidentBytes(uint32_t baseWidth,
                                                uint32_t baseHeight,
                                                uint32_t firstMip,
                                                uint32_t mipCount,
                                                uint32_t arrayLayers) {
    uint64_t bytes = 0;
    for (uint32_t r = 0; r < mipCount; ++r) {
        const uint32_t m = firstMip + r;
        const uint32_t w = std::max(1u, baseWidth >> m);
        const uint32_t h = std::max(1u, baseHeight >> m);
        // BC7: fixed 16 bytes per 4x4 block.
        const uint64_t blocks = static_cast<uint64_t>((w + 3) / 4) * ((h + 3) / 4);
        bytes += blocks * 16u;
    }
    return bytes * std::max(1u, arrayLayers);
}

uint32_t TextureStreamer::AffordableBase(uint32_t width,
                                         uint32_t height,
                                         uint32_t layers,
                                         uint32_t current,
                                         uint32_t wanted,
                                         uint64_t spare) {
    while (current > wanted) {
        const auto cost = EstimateResidentBytes(width, height, current - 1, 1, layers);
        if (cost > spare)
            break;
        spare -= cost;
        --current;
    }
    return current;
}

TextureStreamer::MipTails TextureStreamer::MipTails::FromKtx(ktxTexture2& texture) {
    MipTails tails;
    const auto levels = std::max(1u, texture.numLevels);
    if (levels >= tails.bytes.size())
        throw std::runtime_error("Invalid KTX mip count");
    const auto layers = std::max(1u, texture.numLayers) * std::max(1u, texture.numFaces);
    // Basis uploads transcode to BC7 in PrepareKtxStreamPlan. The remaining
    // formats (including Zstd-compressed RGBA) upload directly.
    const bool basis = ktxTexture2_NeedsTranscoding(&texture);
    for (uint32_t i = levels; i > 0; --i) {
        const auto m = i - 1;
        const uint64_t size =
            basis ? EstimateResidentBytes(texture.baseWidth, texture.baseHeight, m, 1, layers)
                  : ktxTexture_GetImageSize(ktxTexture(&texture), m) * uint64_t(layers);
        const uint64_t slices = std::max(1u, texture.baseDepth >> m);
        tails.bytes[m] = tails.bytes[i] + size * slices;
    }
    return tails;
}

uint32_t TextureStreamer::MipTails::Fit(uint32_t current, uint32_t wanted, uint64_t spare) const {
    if (current >= bytes.size())
        return current;
    const auto before = bytes[current];
    while (current > wanted && bytes[current - 1] - before <= spare)
        --current;
    return current;
}

bool TextureStreamer::upgrade(Entry& e, uint32_t target, uint32_t frame, uint64_t& total) {
    if (total >= config_.budgetBytes)
        return false;
    const auto old = e.residentBase;
    const auto base = e.tails.Fit(old, target, config_.budgetBytes - total);
    if (base == old || !retarget(e, base, frame))
        return false;
    total += e.tails.bytes[base] - e.tails.bytes[old];
    return true;
}

TextureStreamer::InitialCaps TextureStreamer::InitialShares(uint64_t freeBytes,
                                                            size_t count,
                                                            std::vector<uint64_t> opacitySizes,
                                                            uint64_t tailBytes) {
    if (!count || opacitySizes.size() > count)
        return {};
    const auto ordinary = count - opacitySizes.size();
    const auto fair = freeBytes / count;
    if (opacitySizes.empty())
        return {fair, fair};
    // Reserve half for ordinary tails when they are the majority, returning
    // any space beyond their actual cooked size to high-res alpha.
    const auto reserve =
        std::min({tailBytes, freeBytes - freeBytes / 2, freeBytes - fair * opacitySizes.size()});
    const auto budget = freeBytes - reserve;
    std::sort(opacitySizes.begin(), opacitySizes.end());
    uint64_t spent = 0, cap = 0;
    for (size_t i = 0; i < opacitySizes.size(); ++i) {
        cap = (budget - spent) / (opacitySizes.size() - i);
        spent += std::min(cap, opacitySizes[i]);
    }
    return {ordinary ? (freeBytes - spent) / ordinary : 0, cap};
}

uint32_t TextureStreamer::InitialResidentBase(uint32_t fullMips,
                                              uint32_t baseLongSide,
                                              uint32_t minResidentMips,
                                              uint32_t dimCap) {
    uint32_t base = 0;
    const uint32_t maxBase = MaxResidentBase(fullMips, minResidentMips);
    while (base < maxBase) {
        const uint32_t dim = std::max(1u, baseLongSide >> base);
        if (dim <= dimCap)
            break;
        ++base;
    }
    return base;
}

uint32_t TextureStreamer::MaxResidentBase(uint32_t fullMips, uint32_t minResidentMips) {
    if (fullMips <= minResidentMips)
        return 0;
    return fullMips - minResidentMips;
}

uint32_t TextureStreamer::maxBaseFor(uint32_t fullMips) const {
    return MaxResidentBase(fullMips, config_.minResidentMips);
}

uint32_t TextureStreamer::initialBaseFor(uint32_t fullMips, uint32_t baseLongSide) const {
    return InitialResidentBase(
        fullMips, baseLongSide, config_.minResidentMips, config_.initialResidentDimCap);
}

smvk::Holder<smvk::TextureHandle> TextureStreamer::StreamTexture(
    const void* payload,
    size_t payloadSize,
    const std::string& debugName,
    const smvk::ImageCreateInfo& imageCI) {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    if (payload == nullptr || payloadSize == 0) {
        std::cerr << "TextureStreamer: empty payload for " << debugName << std::endl;
        return {};
    }

    if (!IsKtx2Magic(static_cast<const uint8_t*>(payload), payloadSize)) {
        std::cerr << "TextureStreamer: failed to decode " << debugName << " (bad magic)"
                  << std::endl;
        return {};
    }
    const auto decode = [&](ktxTextureCreateFlags flags) -> streaming::KtxImage {
        ktxTexture2* image = nullptr;
        const auto result = ktxTexture2_CreateFromMemory(
            static_cast<const ktx_uint8_t*>(payload), payloadSize, flags, &image);
        if (result != KTX_SUCCESS || !image) {
            std::cerr << "TextureStreamer: failed to decode " << debugName << " code " << result
                      << std::endl;
            return {};
        }
        return streaming::KtxImage(image);
    };
    auto ktxTex = decode(KTX_TEXTURE_CREATE_NO_FLAGS);
    if (!ktxTex)
        return {};
    const uint32_t fullMips = std::max(1u, ktxTex->numLevels);
    const uint32_t baseW = std::max(1u, ktxTex->baseWidth);
    const uint32_t baseH = std::max(1u, ktxTex->baseHeight);
    uint32_t base = initialBaseFor(fullMips, std::max(baseW, baseH));
    auto tail = streaming::ReadInitialTail(*ktxTex, base);
    const uint32_t uploadOrigin = tail ? base : 0;
    if (!tail) {
        // Full chain, unsupported layout or a failed partial read.
        ktxTex = decode(KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT);
        if (!ktxTex)
            return {};
    }
    // The streamer always tracks full-chain mip numbers, even on a retry
    // with fewer resident levels. Only the temporary upload is rebased.
    auto& upload = tail ? *tail : *ktxTex;

    try {
        smvk::ImageCreateInfo ci = imageCI;
        ci.hostTransfer = true;
        smvk::Holder<smvk::TextureHandle> holder;
        for (;;) {
            try {
                holder = ctx_.CreateStreamingTexture(
                    upload, base - uploadOrigin, fullMips - base, debugName.c_str(), ci);
                break;
            } catch (const std::bad_alloc&) {
                if (base >= maxBaseFor(fullMips))
                    throw std::runtime_error("streaming pool exhausted at minimum texture tail");
                ++base;
            }
        }
        if (!holder.valid()) {
            smvk::OnResourceExhaustion("TextureStreamer::StreamTexture");
            return {};
        }

        Entry e{};
        e.handle = holder;
        e.payloadData = payload;
        e.payloadSize = payloadSize;
        e.name = debugName;
        e.fullMips = fullMips;
        e.baseWidth = baseW;
        e.baseHeight = baseH;
        e.tails = MipTails::FromKtx(*ktxTex);
        e.residentBase = base;
        e.demand.desiredBase = base;
        e.demand.lastRequestFrame = 0;
        e.lastChangeFrame = 0;
        registry_->add(EntryKey(holder), std::move(e));
        return holder;
    } catch (const std::exception& ex) {
        std::cerr << "TextureStreamer: failed to upload " << debugName << " : " << ex.what()
                  << std::endl;
        return {};
    }
}

void TextureStreamer::Unregister(smvk::TextureHandle handle) {
    std::lock_guard lock(registry_->mutex);
    registry_->remove(handle);
}

bool TextureStreamer::RegisterExisting(smvk::TextureHandle handle,
                                       const void* payloadData,
                                       size_t payloadSize,
                                       const std::string& debugName,
                                       uint32_t fullMips,
                                       uint32_t baseWidth,
                                       uint32_t baseHeight,
                                       uint32_t arrayLayers,
                                       uint32_t residentBase,
                                       const MipTails* tails,
                                       bool opacityInput) {
    if (handle.empty() || payloadData == nullptr || payloadSize == 0 || fullMips == 0 ||
        baseWidth == 0 || baseHeight == 0 || arrayLayers == 0 || residentBase >= fullMips ||
        fullMips >= MipTails{}.bytes.size())
        return false;
    std::lock_guard<std::mutex> lock(registry_->mutex);
    if (registry_->entries.find(EntryKey(handle)) != registry_->entries.end())
        return false;
    Entry e{};
    e.handle = handle;
    e.payloadData = payloadData;
    e.payloadSize = payloadSize;
    e.name = debugName;
    e.fullMips = fullMips;
    e.baseWidth = baseWidth;
    e.baseHeight = baseHeight;
    if (tails) {
        e.tails = *tails;
    } else {
        for (uint32_t i = fullMips; i > 0; --i)
            e.tails.bytes[i - 1] =
                e.tails.bytes[i] +
                EstimateResidentBytes(baseWidth, baseHeight, i - 1, 1, arrayLayers);
    }
    e.residentBase = residentBase;
    e.opacityInput = opacityInput;
    e.demand.desiredBase = residentBase;
    e.demand.lastRequestFrame = 0;
    e.lastChangeFrame = 0;
    registry_->add(EntryKey(handle), std::move(e));
    return true;
}

void TextureStreamer::RequestMip(smvk::TextureHandle handle,
                                 uint32_t wantedFullMip,
                                 uint32_t frameIndex) {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    auto it = registry_->entries.find(EntryKey(handle));
    if (it == registry_->entries.end())
        return;
    Entry& e = it->second;
    const uint32_t want = std::min(wantedFullMip, e.fullMips - 1);
    e.demand.Request(want, frameIndex, config_.evictCooldownFrames);
}

uint32_t TextureStreamer::ResolveFullMip(uint32_t residentBase,
                                         uint32_t fullMips,
                                         uint32_t reportedLod) {
    if (fullMips == 0)
        return 0;
    const uint64_t want = static_cast<uint64_t>(residentBase) + reportedLod;
    return static_cast<uint32_t>(std::min<uint64_t>(want, fullMips - 1));
}

void TextureStreamer::RequestMipFromLod(smvk::TextureHandle handle,
                                        uint32_t residentLod,
                                        uint32_t frameIndex) {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    auto it = registry_->entries.find(EntryKey(handle));
    if (it == registry_->entries.end())
        return;
    Entry& e = it->second;
    const uint32_t want = ResolveFullMip(e.residentBase, e.fullMips, residentLod);
    e.demand.Request(want, frameIndex, config_.evictCooldownFrames);
}

std::vector<smvk::TextureHandle> TextureStreamer::BuildBindlessSlotMap() const {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    std::vector<smvk::TextureHandle> map;
    for (const auto& [key, e] : registry_->entries) {
        (void)key;
        const uint32_t slot = ctx_.GetTextureBindlessIndex(e.handle);
        if (slot >= map.size())
            map.resize(static_cast<size_t>(slot) + 1);
        map[slot] = e.handle;
    }
    return map;
}

std::vector<TextureStreamer::TextureSlotMeta> TextureStreamer::BuildSlotMeta() const {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    std::vector<TextureSlotMeta> meta;
    for (const auto& [key, e] : registry_->entries) {
        (void)key;
        const uint32_t slot = ctx_.GetTextureBindlessIndex(e.handle);
        if (slot >= meta.size())
            meta.resize(static_cast<size_t>(slot) + 1);
        meta[slot].longSide = std::max(e.baseWidth, e.baseHeight);
        meta[slot].fullMips = e.fullMips;
    }
    return meta;
}
void TextureStreamer::BuildSlotMeta(tour::FrameVector<TextureSlotMeta>& meta) const {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    meta.clear();
    for (const auto& [key, e] : registry_->entries) {
        (void)key;
        const uint32_t slot = ctx_.GetTextureBindlessIndex(e.handle);
        if (slot >= meta.size())
            meta.resize(static_cast<size_t>(slot) + 1);
        meta[slot].longSide = std::max(e.baseWidth, e.baseHeight);
        meta[slot].fullMips = e.fullMips;
    }
}

uint64_t TextureStreamer::SlotMetaEpoch() const {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    return registry_->slotMetaEpoch;
}

void TextureStreamer::RequestMipsByDistance(
    const std::unordered_map<uint32_t, float>& minDistBySlot,
    float viewportHeightPx,
    float fovYRad,
    uint32_t frameIndex,
    float approxWorldSize) {
    // Lock-wait split like Update: the render thread blocks here while
    // retargets (Update) or loads (StreamTexture) hold the mutex.
    std::unique_lock<std::mutex> lock(registry_->mutex, std::defer_lock);
    {
        SMVK_PROFILE_STREAM("TexStreamer_LockWait");
        lock.lock();
    }
    SMVK_PROFILE_STREAM("TexStreamer_RequestByDistance");
    SMVK_PROFILE_TAG("entries", registry_->entries.size());
    SMVK_PROFILE_TAG("slots", minDistBySlot.size());
    for (auto& [key, e] : registry_->entries) {
        (void)key;
        const uint32_t slot = ctx_.GetTextureBindlessIndex(e.handle);
        auto hit = minDistBySlot.find(slot);
        if (hit == minDistBySlot.end())
            continue;
        const uint32_t want = WantedMipForDistance(e.fullMips,
                                                   std::max(e.baseWidth, e.baseHeight),
                                                   hit->second,
                                                   viewportHeightPx,
                                                   fovYRad,
                                                   approxWorldSize,
                                                   config_.mipBias);
        const uint32_t clamped = std::min(want, e.fullMips - 1);
        e.demand.Request(clamped, frameIndex, config_.evictCooldownFrames);
    }
}
void TextureStreamer::RequestMipsByDistance(
    const TextureStreamer::FrameMinDistanceMap& minDistBySlot,
    float viewportHeightPx,
    float fovYRad,
    uint32_t frameIndex,
    float approxWorldSize) {
    // Lock-wait split like Update: the render thread blocks here while
    // retargets (Update) or loads (StreamTexture) hold the mutex.
    std::unique_lock<std::mutex> lock(registry_->mutex, std::defer_lock);
    {
        SMVK_PROFILE_STREAM("TexStreamer_LockWait");
        lock.lock();
    }
    SMVK_PROFILE_STREAM("TexStreamer_RequestByDistance");
    SMVK_PROFILE_TAG("entries", registry_->entries.size());
    SMVK_PROFILE_TAG("slots", minDistBySlot.size());
    for (auto& [key, e] : registry_->entries) {
        (void)key;
        const uint32_t slot = ctx_.GetTextureBindlessIndex(e.handle);
        auto hit = minDistBySlot.find(slot);
        if (hit == minDistBySlot.end())
            continue;
        const uint32_t want = WantedMipForDistance(e.fullMips,
                                                   std::max(e.baseWidth, e.baseHeight),
                                                   hit->second,
                                                   viewportHeightPx,
                                                   fovYRad,
                                                   approxWorldSize,
                                                   config_.mipBias);
        const uint32_t clamped = std::min(want, e.fullMips - 1);
        e.demand.Request(clamped, frameIndex, config_.evictCooldownFrames);
    }
}

uint32_t TextureStreamer::WantedMipForScreenCoverage(uint32_t fullMips,
                                                     uint32_t baseLongSide,
                                                     float screenCoveragePx) const {
    return WantedMipForScreenCoverage(fullMips, baseLongSide, screenCoveragePx, config_.mipBias);
}

uint32_t TextureStreamer::WantedMipForScreenCoverage(uint32_t fullMips,
                                                     uint32_t baseLongSide,
                                                     float screenCoveragePx,
                                                     float mipBias) {
    if (fullMips == 0)
        return 0;
    const float coverage = std::max(1.0f, screenCoveragePx);
    const float ratio = static_cast<float>(std::max(1u, baseLongSide)) / coverage;
    float mip = std::ceil(std::log2(std::max(1.0f, ratio))) + mipBias;
    mip = std::clamp(mip, 0.0f, static_cast<float>(fullMips - 1));
    return static_cast<uint32_t>(mip);
}

uint32_t TextureStreamer::WantedMipForDistance(uint32_t fullMips,
                                               uint32_t baseLongSide,
                                               float distance,
                                               float viewportHeightPx,
                                               float fovYRad,
                                               float approxWorldSize) const {
    return WantedMipForDistance(fullMips,
                                baseLongSide,
                                distance,
                                viewportHeightPx,
                                fovYRad,
                                approxWorldSize,
                                config_.mipBias);
}

uint32_t TextureStreamer::WantedMipForDistance(uint32_t fullMips,
                                               uint32_t baseLongSide,
                                               float distance,
                                               float viewportHeightPx,
                                               float fovYRad,
                                               float approxWorldSize,
                                               float mipBias) {
    const float dist = std::max(0.001f, distance);
    const float height = std::max(1.0f, viewportHeightPx);
    const float halfTan = std::tan(std::max(0.001f, fovYRad) * 0.5f);
    const float coverage =
        height * std::max(0.001f, approxWorldSize) / (2.0f * dist * std::max(1e-6f, halfTan));
    return WantedMipForScreenCoverage(fullMips, baseLongSide, coverage, mipBias);
}

bool TextureStreamer::retarget(Entry& e, uint32_t newBase, uint32_t frameIndex) {
    if (newBase == e.residentBase)
        return true;
    if (!registry_->decodes->budget.limit)
        return false;
    // The physical pool includes pending frees and alignment. Don't repeat
    // expensive decodes every frame while waiting for old views to retire.
    if (e.allocationBlocked && frameIndex - e.allocationFailureFrame < 8u)
        return false;
    e.allocationBlocked = false;

    SMVK_PROFILE_STREAM("TexStreamer_Retarget");
    SMVK_PROFILE_TAG("payloadKB", e.payloadSize / 1024);
    SMVK_PROFILE_TAG("oldBase", e.residentBase);
    SMVK_PROFILE_TAG("newBase", newBase);
    if (!IsKtx2Magic(static_cast<const uint8_t*>(e.payloadData), e.payloadSize)) {
        std::cerr << "TextureStreamer: re-decode failed for " << e.name << " (bad magic)"
                  << std::endl;
        return false;
    }
    // A completed decode contains all levels. Reuse it for the CURRENT
    // target chosen by Update/WarmVisibleMips, never a stale mip request.
    Decodes::Job* job = nullptr;
    try {
        job = registry_->decodes->poll(e, frameIndex);
        if (!job || !registry_->decodes->budget.remaining)
            return false;
    } catch (const std::exception& ex) {
        // Worker creation can fail under resource pressure. Keep the
        // previous image and apply the same backoff as a pool miss.
        std::fprintf(
            stderr, "[TexStream] decode unavailable for '%s': %s\n", e.name.c_str(), ex.what());
        e.allocationBlocked = true;
        e.allocationFailureFrame = frameIndex;
        return false;
    }
    // Keep ownership through the final upload, including on cancellation
    // and failures. A changed target invalidates only the private image.
    struct Retire {
        Decodes::Job* job;
        ~Retire() {
            if (job)
                job->retire();
        }
    } retire{job};
    if (job->target != newBase) {
        job->upload = {};
        job->target = newBase;
    }
    auto& decoded = job->decoded;
    auto* ktxTex = decoded.texture.get();
    if (decoded.status != KTX_SUCCESS || !ktxTex) {
        std::cerr << "TextureStreamer: re-decode failed for " << e.name << " code "
                  << decoded.status << std::endl;
        return false;
    }
    const bool texTrace = std::getenv("TOURMALINE_TEXSTREAM_TRACE") != nullptr;
    const auto traceT1 = std::chrono::steady_clock::now();

    // Render-thread transcode POLICY (see TextureStreamerConfig): a
    // Basis-family payload re-decoded at a demand upgrade/downgrade.
    // The cook contract (streaming paks embed GPU-ready texels) means a
    // shipped App never legitimately sees one — REFUSE loudly and swap
    // the entry's backing to the solid-pink error texture
    // (structure-mirrored, so the handle/view/bindless slot all keep
    // working) instead of paying a full synchronous transcode on the
    // render thread (tens to ~150 ms for 2-4K textures — the exact hitch
    // this pipeline is built to never have): the error is REPORTED and
    // the pink surface is the visible "recook the pak" flag; the entry
    // is pinned (errorPinned) so demand never re-attempts the same
    // broken payload. Authoring hosts (the editor — clusters stash
    // SOURCE bytes by design, a foreign Basis .ktx2 rides the pool
    // verbatim until the cook converts it) instead TRANSCODE in place
    // (the same Basis->BC7 the first load runs) and proceed with the
    // real content — correct, with a hitch. Unreachable for freshly
    // cooked paks (the cook pink-embeds failed transcodes).
    if (ktxTexture2_NeedsTranscoding(ktxTex) && !config_.allowRetargetTranscode) {
        std::fprintf(stderr,
                     "[TexStream] retarget refused: '%s' carries a Basis-family payload "
                     "(a synchronous transcode on the render thread would follow). "
                     "Streaming paks must embed GPU-ready BCn textures — recook the pak "
                     "and retry. Swapping in the pink error texture (entry pinned).\n",
                     e.name.c_str());
        std::fflush(stderr);
        ktxTexture2* pink = smvk::CreatePinkKtx2(*ktxTex);
        if (!pink) {
            std::fprintf(stderr,
                         "[TexStream] pink error texture mint failed for '%s' "
                         "(skipping the retarget; residency stands).\n",
                         e.name.c_str());
            return false;
        }
        streaming::KtxImage pinkGuard(pink);
        try {
            ctx_.RetargetStreamingTexture(
                e.handle, *pink, newBase, e.fullMips - newBase, e.name.c_str());
        } catch (const std::exception& ex) {
            std::fprintf(stderr,
                         "[TexStream] pink error swap failed for '%s': %s "
                         "(skipping the retarget; residency stands).\n",
                         e.name.c_str(),
                         ex.what());
            return false;
        }
        e.errorPinned = true;
        registry_->publish(e, newBase);
        e.lastChangeFrame = frameIndex;
        return true;
    }

    try {
        SMVK_PROFILE_STREAM("TexStreamer_RetargetUpload");
        const auto before = registry_->decodes->budget.remaining;
        const bool complete = ctx_.StageStreamingTexture(e.handle,
                                                         *ktxTex,
                                                         newBase,
                                                         e.fullMips - newBase,
                                                         e.name.c_str(),
                                                         job->upload,
                                                         registry_->decodes->budget);
        if (texTrace)
            std::fprintf(
                stderr,
                "[TexStream] frame=%u bytes=%llu remaining=%llu publish=%d '%s'\n",
                frameIndex,
                static_cast<unsigned long long>(before - registry_->decodes->budget.remaining),
                static_cast<unsigned long long>(registry_->decodes->budget.remaining),
                int(complete),
                e.name.c_str());
        if (!complete) {
            retire.job = nullptr;
            return false;
        }
    } catch (const std::bad_alloc&) {
        registry_->allocationMiss.store(true, std::memory_order_relaxed);
        e.allocationBlocked = true;
        e.allocationFailureFrame = frameIndex;
        return false;
    } catch (const std::exception& ex) {
        std::cerr << "TextureStreamer: retarget failed for " << e.name << " (base "
                  << e.residentBase << " -> " << newBase << ") : " << ex.what() << std::endl;
        return false;
    }
    const auto traceT2 = std::chrono::steady_clock::now();
    if (texTrace) {
        using msd = std::chrono::duration<double, std::milli>;
        std::fprintf(stderr,
                     "[TexStream] retarget '%s' %ux%u mips %u base %u->%u: decode %.1fms upload "
                     "%.1fms (payload %.1f MB)\n",
                     e.name.c_str(),
                     e.baseWidth,
                     e.baseHeight,
                     e.fullMips,
                     e.residentBase,
                     newBase,
                     decoded.decodeMs,
                     msd(traceT2 - traceT1).count(),
                     static_cast<double>(e.payloadSize) / (1024.0 * 1024.0));
        std::fflush(stderr);
    }

    registry_->publish(e, newBase);
    e.lastChangeFrame = frameIndex;
    return true;
}

uint32_t TextureStreamer::Update(uint32_t frameIndex,
                                 std::span<const smvk::TextureHandle> prefetch) {
    // Lock-wait split out as its own scope: contention here shows up as
    // TexStreamer_LockWait overlapping whoever holds the mutex (retarget
    // KTX decodes + uploads from the render thread, or StreamTexture
    // loads from workers).
    std::unique_lock<std::mutex> lock(registry_->mutex, std::defer_lock);
    {
        SMVK_PROFILE_STREAM("TexStreamer_LockWait");
        lock.lock();
    }
    SMVK_PROFILE_STREAM("TexStreamer_Update");
    registry_->decodes->beginFrame(frameIndex, config_.stagingBytesPerFrame);
    registry_->decodes->discardUnused(frameIndex);
    SMVK_PROFILE_TAG("entries", registry_->entries.size());
    // 1. Decay demand for textures nobody asked for recently. Without this
    //    the first close-up would pin full res forever. Pinned (pink error)
    //    entries stay inert: their demand never moves again.
    for (auto& [key, e] : registry_->entries) {
        (void)key;
        if (e.errorPinned)
            continue;
        e.demand.Decay(frameIndex, config_.evictCooldownFrames, maxBaseFor(e.fullMips));
    }

    // 2. Upgrades: demand is sharper than residency. Biggest deficit first
    //    (pops in where it matters most), cheapest first on ties. Pinned
    //    (pink error) entries never re-attempt their broken payload.
    struct Candidate {
        Entry* e;
        uint32_t deficit;
    };
    // Update is render-thread-only, within the renderer's frame scratch lifetime.
    tour::FrameVector<Candidate> upgrades{
        tour::LinearAllocatorSTL<Candidate>{&tour::FrameAllocator()}};
    for (auto& [key, e] : registry_->entries) {
        (void)key;
        if (e.errorPinned)
            continue; // pink error entry: demand is final
        if (e.demand.desiredBase < e.residentBase)
            upgrades.push_back({&e, e.residentBase - e.demand.desiredBase});
    }
    std::sort(upgrades.begin(), upgrades.end(), [](const Candidate& a, const Candidate& b) {
        if (a.deficit != b.deficit)
            return a.deficit > b.deficit;
        return a.e->tails.bytes[a.e->demand.desiredBase] <
               b.e->tails.bytes[b.e->demand.desiredBase];
    });

    // Make room before promoting. With strict admission a policy that
    // waits for oversubscription would never release stale mips at capacity.
    const auto bytes = [](const Entry& e, uint32_t base) { return e.tails.bytes[base]; };
    uint64_t total = registry_->resident.load(std::memory_order_relaxed);
    registry_->allocationMiss.store(false, std::memory_order_relaxed);
    uint64_t reserve = 0;
    for (size_t i = 0; i < std::min<size_t>(upgrades.size(), config_.maxUpgradesPerFrame); ++i) {
        const Entry& e = *upgrades[i].e;
        const auto extra = bytes(e, e.demand.desiredBase) - bytes(e, e.residentBase);
        reserve += std::min(extra, config_.budgetBytes - reserve);
    }
    uint32_t downgradesDone = 0;
    if (total > config_.budgetBytes - reserve) {
        SMVK_PROFILE_STREAM("TexStreamer_Downgrades");
        tour::FrameVector<Entry*> cands{tour::LinearAllocatorSTL<Entry*>{&tour::FrameAllocator()}};
        for (auto& pair : registry_->entries) {
            auto& e = pair.second;
            if (!e.errorPinned && e.residentBase < maxBaseFor(e.fullMips) &&
                e.demand.desiredBase > e.residentBase)
                cands.push_back(&e);
        }
        // An RT opacity input also backs micromaps. Changing even one
        // such mip can invalidate the acceleration structure. Reclaim stale
        // ordinary mips first. Masks remain evictable under real pressure.
        std::sort(cands.begin(), cands.end(), [&](Entry* a, Entry* b) {
            if (a->opacityInput != b->opacityInput)
                return !a->opacityInput;
            return bytes(*a, a->residentBase) > bytes(*b, b->residentBase);
        });
        uint32_t attempts = 0;
        for (Entry* e : cands) {
            if (total <= config_.budgetBytes - reserve ||
                attempts++ >= config_.maxDowngradesPerFrame)
                break;
            const auto target = std::min(e->demand.desiredBase, maxBaseFor(e->fullMips));
            const auto reclaimed = bytes(*e, e->residentBase) - bytes(*e, target);
            if (retarget(*e, target, frameIndex)) {
                ++downgradesDone;
                total -= reclaimed;
            }
        }
    }

    const uint64_t beforeUpgrades = total;
    uint32_t upgradesDone = 0;
    {
        SMVK_PROFILE_STREAM("TexStreamer_Upgrades");
        SMVK_PROFILE_TAG("candidates", upgrades.size());
        uint32_t attempts = 0;
        for (Candidate& c : upgrades) {
            if (total >= config_.budgetBytes || attempts >= config_.maxUpgradesPerFrame)
                break;
            if (upgrade(*c.e, c.e->demand.desiredBase, frameIndex, total)) {
                ++upgradesDone;
                ++attempts;
            } else if (c.e->allocationBlocked && c.e->allocationFailureFrame == frameIndex) {
                ++attempts;
            }
        }
    }

    // Published upgrades already count as resident. Only the remaining
    // request can put pressure on standby. Never reserve for speculation.
    registry_->reserve.store(reserve - std::min(reserve, total - beforeUpgrades),
                             std::memory_order_relaxed);

    // Collection hints are disposable. Share the demand uploader and staging
    // ceiling, never raise desiredBase or trigger evictions for speculation.
    // A visible request always owns any in-progress upload of that texture.
    uint32_t prefetched = 0;
    if (!downgradesDone && upgrades.empty() && config_.maxUpgradesPerFrame) {
        for (auto handle : prefetch) {
            auto it = registry_->entries.find(EntryKey(handle));
            if (it == registry_->entries.end())
                continue;
            auto& e = it->second;
            // A speculative alpha change could stall on a complete masked
            // BLAS rebuild. Only actual demand may promote a budgeted mask.
            if (e.opacityInput || e.errorPinned || !e.residentBase ||
                total >= config_.budgetBytes ||
                bytes(e, 0) - bytes(e, e.residentBase) > config_.budgetBytes - total)
                continue;
            // A single speculative upload per tick bounds decode/descriptor work.
            if (upgrade(e, 0, frameIndex, total)) {
                ++upgradesDone;
                ++prefetched;
            }
            break;
        }
    }
    // Retain demand until the cooldown expires to avoid oscillating on
    // feedback that arrives less frequently than the frame tick.
    statsUpgrades_ = upgradesDone;
    statsDowngrades_ = downgradesDone;
    return prefetched;
}

uint32_t TextureStreamer::WarmVisibleMips(const FrameMinDistanceMap& coveragePx,
                                          uint32_t frameIndex,
                                          uint64_t residentBytes,
                                          std::chrono::steady_clock::time_point start,
                                          float budgetMs) {
    using namespace std::chrono;
    const auto expired = [&] {
        return duration<double, std::milli>(steady_clock::now() - start).count() >= budgetMs;
    };
    if (coveragePx.empty() || !(budgetMs > 0) || !std::isfinite(budgetMs) || expired())
        return 0;
    std::unique_lock<std::mutex> lock(registry_->mutex, std::try_to_lock);
    if (!lock || statsUpgrades_ >= config_.maxUpgradesPerFrame ||
        residentBytes >= config_.budgetBytes)
        return 0;
    registry_->decodes->beginFrame(frameIndex, config_.stagingBytesPerFrame);

    struct Candidate {
        Entry* entry;
        uint32_t target;
        float pixels;
    };
    tour::FrameVector<Candidate> pending{
        tour::LinearAllocatorSTL<Candidate>{&tour::FrameAllocator()}};
    uint32_t scanned = 0;
    for (auto& [key, e] : registry_->entries) {
        (void)key;
        if ((++scanned & 63u) == 0 && expired())
            return 0;
        // Don't restart a multi-frame demand upload with a competing
        // warmup target every tick. Let normal demand publish first.
        if (e.errorPinned || !e.residentBase || e.demand.desiredBase < e.residentBase)
            continue;
        const auto it = coveragePx.find(ctx_.GetTextureBindlessIndex(e.handle));
        if (it == coveragePx.end())
            continue;
        const uint32_t want =
            WantedMipForScreenCoverage(e.fullMips, std::max(e.baseWidth, e.baseHeight), it->second);
        if (want < e.residentBase)
            pending.push_back({&e, want, it->second});
    }
    // Build once in linear time. Usually only one or two candidates fit
    // before the deadline, so avoid sorting every visible texture.
    const auto smaller = [](const Candidate& a, const Candidate& b) { return a.pixels < b.pixels; };
    std::make_heap(pending.begin(), pending.end(), smaller);

    uint32_t done = 0;
    while (!pending.empty() && statsUpgrades_ < config_.maxUpgradesPerFrame && !expired()) {
        std::pop_heap(pending.begin(), pending.end(), smaller);
        const Candidate c = pending.back();
        pending.pop_back();
        auto& e = *c.entry;
        if (!upgrade(e, c.target, frameIndex, residentBytes))
            continue;
        const auto target = e.residentBase;
        ++statsUpgrades_;
        ++done;
        e.demand.Request(target, frameIndex, config_.evictCooldownFrames);
    }
    return done;
}

bool TextureStreamer::CoversPageImages(WorldPage& page) const {
    if (page.textureStreams_.lock() != registry_)
        return false;
    bool covered = true;
    std::lock_guard lock(registry_->mutex);
    page.textures.forEach([&](const auto& holder) {
        covered = covered && registry_->entries.contains(EntryKey(holder));
    });
    return covered;
}

bool TextureStreamer::PageCachePressure() const {
    const auto budget = config_.budgetBytes;
    const auto requested = registry_->reserve.load(std::memory_order_relaxed);
    return registry_->allocationMiss.load(std::memory_order_relaxed) ||
           registry_->resident.load(std::memory_order_relaxed) >
               budget - std::min(requested, budget);
}

TextureStreamingStats TextureStreamer::GetStats() const {
    SMVK_PROFILE_STREAM("TexStreamer_GetStats");
    std::lock_guard<std::mutex> lock(registry_->mutex);
    TextureStreamingStats s{};
    s.textureCount = static_cast<uint32_t>(registry_->entries.size());
    s.upgradesLastUpdate = statsUpgrades_;
    s.downgradesLastUpdate = statsDowngrades_;
    s.stagedBytes = registry_->decodes->budget.limit - registry_->decodes->budget.remaining;
    for (const auto& [key, e] : registry_->entries) {
        (void)key;
        s.fullBytes += e.tails.bytes[0];
        s.residentBytes += e.tails.bytes[e.residentBase];
        if (e.residentBase == 0)
            ++s.fullResidentCount;
    }
    return s;
}

std::vector<TextureStreamEntryDebug> TextureStreamer::GetEntriesDebug() const {
    std::lock_guard<std::mutex> lock(registry_->mutex);
    std::vector<TextureStreamEntryDebug> out;
    out.reserve(registry_->entries.size());
    for (const auto& [key, e] : registry_->entries) {
        (void)key;
        TextureStreamEntryDebug d{};
        d.handleIndex = e.handle.index();
        d.handleGen = e.handle.gen();
        d.name = e.name;
        d.fullMips = e.fullMips;
        d.residentBase = e.residentBase;
        d.desiredBase = e.demand.desiredBase;
        d.residentWidth = std::max(1u, e.baseWidth >> e.residentBase);
        d.residentHeight = std::max(1u, e.baseHeight >> e.residentBase);
        d.residentBytes = e.tails.bytes[e.residentBase];
        d.fullBytes = e.tails.bytes[0];
        d.lastRequestFrame = e.demand.lastRequestFrame;
        out.push_back(std::move(d));
    }
    std::sort(out.begin(),
              out.end(),
              [](const TextureStreamEntryDebug& a, const TextureStreamEntryDebug& b) {
                  return a.residentBytes > b.residentBytes;
              });
    return out;
}

} // namespace tour
