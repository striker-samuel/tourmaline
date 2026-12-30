// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// retirement_fuzz: randomized soak for the deferred-destruction retirement
// system (GPU resource retirement vs frames in flight) on a real offscreen
// Vulkan context - no swapchain, no presentation.
//
// What is fuzzed (the three retirement legs + the drain):
//   * WorldPage mesh heap ranges: UploadMesh / UploadMeshes /
//     UploadStaticMeshesDirect (incl. degenerate entries -> the all-or-nothing
//     carve-loop rollback) + DestroyMesh, whose virtual-block frees must be
//     RETIREMENT-ORDERED (DeferDestroy), never in place.
//   * Bindless descriptor slots: CreateTexture + Holder release (the
//     destroy(TextureHandle) chain) - the slot must stay HELD until its
//     retire key drains, then recycle.
//   * ProcessDeferrredTasks drain cadence.
//
// The fake swapchain: the fuzzer owns a private TIMELINE semaphore and plays
// the retirement contract's both sides, like VulkanSwapchain does:
//   NotifyGraphicsSubmit(sem, v) + vkSignalSemaphore(sem, v)
//     == "frame v submitted and completed" (published + completed in one
//        step - the streamer's dedicated-queue transfer submits WAIT the
//        last published graphics point, so a lagging host-side completion
//        would deadlock the single-threaded fuzz host inside DeferDestroy's
//        waitAll; the real swapchain's completions are GPU-signaled)
//   ProcessDeferrredTasks() == the between-frames drain
// Only the fuzzer signals this semaphore, so the model knows EXACTLY when a
// retirement has drained: DeferDestroy keys a destroy at
//   published + smvk::limits::MaxFramesInFlight   (the retire margin rule)
// and it drains once (counter >= key) AND (a drain ran past that signal).
//
// Oracles (checked after EVERY op):
//   1. EXACT block accounting: vmaGetVirtualBlockStatistics must equal the
//      model's live + UNDRAINED-retiring ranges (count + used bytes, both the
//      vertex and the index block). A premature free (the pre-fix immediate
//      vmaVirtualFree) drops the stats below the model at the very first
//      destroy; a leak (a rollback that loses ranges) leaves them above.
//   2. Range disjointness: live + undrained-retiring ranges must be pairwise
//      disjoint per block (a premature free hands the same range to a new
//      mesh while the model still holds it retiring).
//   3. Bindless slot hold: a newly created texture's slot must not collide
//      with any live or undrained-retiring slot (the pre-fix immediate
//      bindless release recycled the slot under in-flight retirement).
//   4. Full reclaim at the end: destroy everything, complete the timeline,
//      drain - both blocks must return to zero allocations / zero used bytes.
//
// Deterministic: fixed default seed + iteration count, overridable via
// TOURMALINE_FUZZ_SEED / TOURMALINE_FUZZ_ITERS; a failure prints the seed +
// iteration + expected/actual for exact reproduction.
//
// Hand-rolled runner (no test framework dependency), like the other tests.

#include "Vulkan/detail/vulkan_impl.h"
#include <Engine/App/scene_page_streamer.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/ktx_write.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Renderer/texture_streamer.h>
#include <ktx.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <random>
#include <vector>

namespace {

int g_checks = 0;

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

// One heap range (vertex units for the vertex block, bytes for the index
// block). retirePoint == 0 means LIVE; otherwise the retire key the owning
// resource's free was deferred at (published + smvk::limits::MaxFramesInFlight).
struct RangeRow {
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t retirePoint = 0;
};

bool Overlaps(const RangeRow& a, const RangeRow& b) {
    return a.base < b.base + b.size && b.base < a.base + a.size;
}

// One live mesh: the handle + the EXACT rows it owns (no row matching at
// destroy time - the rows ride with the entry).
struct MeshEntry {
    tour::WorldPageStaticMeshHandle handle;
    RangeRow vertex;
    RangeRow index; // size 0 = index-free mesh
};

struct FuzzModel {
    std::vector<RangeRow> vertexRetiring;
    std::vector<RangeRow> indexRetiring;
    std::vector<RangeRow> texSlotsRetiring; // base = bindless slot, size = 1
    std::vector<MeshEntry> entries;
    std::vector<smvk::Holder<smvk::TextureHandle>> textures;
    std::vector<uint32_t> texSlotsLive;
    uint64_t published = 0; // last NotifyGraphicsSubmit value
    uint64_t signaled = 0;  // timeline semaphore counter (fuzzer-signaled)
    uint64_t processed = 0; // counter value at the last drain: retires with
                            // key <= processed have drained

    [[nodiscard]] bool Held(uint64_t point) const {
        return point > processed;
    }

    void PruneDrained() {
        auto drained = [this](const RangeRow& r) { return !Held(r.retirePoint); };
        vertexRetiring.erase(std::remove_if(vertexRetiring.begin(), vertexRetiring.end(), drained),
                             vertexRetiring.end());
        indexRetiring.erase(std::remove_if(indexRetiring.begin(), indexRetiring.end(), drained),
                            indexRetiring.end());
        texSlotsRetiring.erase(
            std::remove_if(texSlotsRetiring.begin(), texSlotsRetiring.end(), drained),
            texSlotsRetiring.end());
    }
};

FuzzModel g_model;
uint64_t g_seed = 0;

[[noreturn]] void Fail(const char* what, uint32_t iter, const char* op, const char* detail) {
    std::printf("FAIL %s (seed %llu, iter %u, op '%s'): %s\n",
                what,
                (unsigned long long)g_seed,
                iter,
                op ? op : "?",
                detail ? detail : "?");
    std::printf("     reproduce: TOURMALINE_FUZZ_SEED=%llu\n", (unsigned long long)g_seed);
    std::exit(1);
}

// ---------------------------------------------------------------------------
// The oracle: exact block accounting + disjointness against the model
// ---------------------------------------------------------------------------
void CheckBlocks(uint32_t iter, const char* op) {
    FuzzModel& m = g_model;
    smvk::StaticHeapArena::Statistics vs{}, is{};
    vs = smvk::staticVertexFmtHeap.m_staticVertexBlock.Stats();
    is = smvk::staticVertexFmtHeap.m_staticIndexBlock.Stats();

    uint32_t wantVertexCount = 0, wantIndexCount = 0;
    uint64_t wantVertexBytes = 0, wantIndexBytes = 0;
    for (const MeshEntry& e : m.entries) {
        ++wantVertexCount;
        wantVertexBytes += e.vertex.size;
        if (e.index.size) {
            ++wantIndexCount;
            wantIndexBytes += e.index.size;
        }
    }
    for (const RangeRow& r : m.vertexRetiring)
        if (m.Held(r.retirePoint)) {
            ++wantVertexCount;
            wantVertexBytes += r.size;
        }
    for (const RangeRow& r : m.indexRetiring)
        if (m.Held(r.retirePoint)) {
            ++wantIndexCount;
            wantIndexBytes += r.size;
        }

    char detail[256];
    if (vs.allocationCount != wantVertexCount || vs.allocationBytes != wantVertexBytes) {
        std::snprintf(detail,
                      sizeof detail,
                      "vertex block allocs %llu (want %u), used %llu (want %llu): "
                      "premature free (stats below model) or leak (above)",
                      static_cast<unsigned long long>(vs.allocationCount),
                      wantVertexCount,
                      (unsigned long long)vs.allocationBytes,
                      (unsigned long long)wantVertexBytes);
        Fail("vertex-block accounting", iter, op, detail);
    }
    if (is.allocationCount != wantIndexCount || is.allocationBytes != wantIndexBytes) {
        std::snprintf(detail,
                      sizeof detail,
                      "index block allocs %llu (want %u), used %llu (want %llu)",
                      static_cast<unsigned long long>(is.allocationCount),
                      wantIndexCount,
                      (unsigned long long)is.allocationBytes,
                      (unsigned long long)wantIndexBytes);
        Fail("index-block accounting", iter, op, detail);
    }

    // Disjointness: live + undrained-retiring must never overlap per block
    // (a premature free hands the same range to a new mesh while the model
    // still holds it retiring).
    std::vector<RangeRow> heldV, heldI;
    for (const MeshEntry& e : m.entries) {
        heldV.push_back(e.vertex);
        if (e.index.size)
            heldI.push_back(e.index);
    }
    for (const RangeRow& r : m.vertexRetiring)
        if (m.Held(r.retirePoint))
            heldV.push_back(r);
    for (const RangeRow& r : m.indexRetiring)
        if (m.Held(r.retirePoint))
            heldI.push_back(r);
    for (size_t a = 0; a < heldV.size(); ++a)
        for (size_t b = a + 1; b < heldV.size(); ++b)
            if (Overlaps(heldV[a], heldV[b])) {
                std::snprintf(detail,
                              sizeof detail,
                              "vertex ranges [%llu+%llu) and [%llu+%llu) overlap",
                              (unsigned long long)heldV[a].base,
                              (unsigned long long)heldV[a].size,
                              (unsigned long long)heldV[b].base,
                              (unsigned long long)heldV[b].size);
                Fail("vertex-range disjointness", iter, op, detail);
            }
    for (size_t a = 0; a < heldI.size(); ++a)
        for (size_t b = a + 1; b < heldI.size(); ++b)
            if (Overlaps(heldI[a], heldI[b])) {
                std::snprintf(detail,
                              sizeof detail,
                              "index ranges [%llu+%llu) and [%llu+%llu) overlap",
                              (unsigned long long)heldI[a].base,
                              (unsigned long long)heldI[a].size,
                              (unsigned long long)heldI[b].base,
                              (unsigned long long)heldI[b].size);
                Fail("index-range disjointness", iter, op, detail);
            }

    // Bindless slots: every live or undrained-retiring slot is unique.
    std::vector<uint64_t> slots;
    for (uint32_t s : m.texSlotsLive)
        slots.push_back(s);
    for (const RangeRow& r : m.texSlotsRetiring)
        if (m.Held(r.retirePoint))
            slots.push_back(r.base);
    for (size_t a = 0; a < slots.size(); ++a)
        for (size_t b = a + 1; b < slots.size(); ++b)
            if (slots[a] == slots[b]) {
                std::snprintf(detail,
                              sizeof detail,
                              "bindless slot %llu held twice (live/retiring)",
                              (unsigned long long)slots[a]);
                Fail("bindless-slot uniqueness", iter, op, detail);
            }
    ++g_checks; // one accounting check per op
}

// The bindless-slot hold oracle at creation time: a newly created texture's
// slot must not collide with any live or UNDRAINED-RETIRING slot (the pre-fix
// immediate bindless release recycled the slot under in-flight retirement).
void CheckNewSlot(uint32_t slot, uint32_t iter, const char* op) {
    FuzzModel& m = g_model;
    char detail[160];
    for (uint32_t s : m.texSlotsLive)
        if (s == slot) {
            std::snprintf(
                detail, sizeof detail, "new texture slot %u collides with LIVE slot", slot);
            Fail("bindless-slot hold", iter, op, detail);
        }
    for (const RangeRow& r : m.texSlotsRetiring)
        if (m.Held(r.retirePoint) && r.base == slot) {
            std::snprintf(detail,
                          sizeof detail,
                          "new texture slot %u recycled while its retirement "
                          "(key %llu > processed %llu) is still undrained",
                          slot,
                          (unsigned long long)r.retirePoint,
                          (unsigned long long)m.processed);
            Fail("bindless-slot hold", iter, op, detail);
        }
}

// Small real tail images. Request the full chain and drop the page on
// the very first poll, while the worker still owns the decode or its result.
void TestStreamedPageRetirement(smvk::ResourceManager& rm) {
    const auto check = [](bool ok, const char* message) {
        if (!ok)
            Fail("streamed page", 0, "retire", message);
        ++g_checks;
    };
    ktxTextureCreateInfo ci{};
    ci.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
    ci.baseWidth = ci.baseHeight = 256;
    ci.baseDepth = ci.numLayers = ci.numFaces = 1;
    ci.numDimensions = 2;
    ci.numLevels = 9;
    ktxTexture2* raw{};
    check(ktxTexture2_Create(&ci, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &raw) == KTX_SUCCESS, "create");
    std::memset(raw->pData, 115, raw->dataSize);
    check(ktxTexture2_DeflateZstd(raw, 3) == KTX_SUCCESS, "compress");
    std::vector<uint8_t> encoded;
    check(tour::WriteKtx2Blob(*raw, encoded), "encode");
    ktxTexture_Destroy(ktxTexture(raw));
    auto streamer = std::make_unique<tour::TextureStreamer>(rm);
    auto page = std::make_unique<tour::WorldPage>(&rm);
    const auto attach = [&](tour::WorldPage& target) {
        streamer->TrackPage(target);
        target.SetTextureSource("leaf", encoded);
        auto* source = target.GetTextureSource("leaf");
        smvk::ImageCreateInfo tail{};
        tail.type = smvk::ImageType::Image2D;
        tail.extent = {2, 2, 1};
        tail.format = smvk::Format::RGBA8_UNorm;
        tail.usage = smvk::ImageUsage::Sampled;
        tail.name = "streamed page tail";
        auto image = rm.CreateTexture(tail, nullptr);
        smvk::TextureHandle h = image;
        target.textures.create(std::move(image));
        target.RegisterTextureUri("leaf", h);
        check(source && streamer->RegisterExisting(
                            h, source->data(), source->size(), "leaf", 9, 256, 256, 1, 7),
              "register");
        return h;
    };
    const auto first = attach(*page);
    const auto initial = streamer->GetStats().residentBytes;
    check(initial > 0, "charged tail");
    auto config = streamer->GetConfig();
    config.budgetBytes = initial;
    streamer->SetConfig(config);
    check(!streamer->PageCachePressure(), "fits exactly");
    config.budgetBytes = initial - 1;
    streamer->SetConfig(config);
    check(streamer->PageCachePressure(), "tail pressure");
    config.budgetBytes = 1u << 20;
    streamer->SetConfig(config);
    {
        auto dropping = std::make_unique<tour::WorldPage>(&rm);
        const auto second = attach(*dropping);
        check(streamer->GetStats().residentBytes == initial * 2, "independent owners");
        streamer->RequestMip(second, 0, 40);
        streamer->Update(40);
    }
    const auto epoch = streamer->SlotMetaEpoch();
    check(streamer->GetStats().residentBytes == initial && streamer->GetStats().textureCount == 1,
          "late page dropped");
    page->SetTextureSource("leaf", {1, 2, 3});
    check(streamer->GetStats().textureCount == 0 && streamer->SlotMetaEpoch() == epoch + 1,
          "source replaced");
    check(!streamer->PageCachePressure(), "retirement credit");
    page->UnregisterStreamedTexture(first);
    check(streamer->SlotMetaEpoch() == epoch + 1, "double unregister");
    attach(*page);
    page->ReleaseTextureSources();
    check(!streamer->GetStats().residentBytes, "sources released");
    attach(*page);
    page->UnregisterUri("leaf");
    check(!streamer->GetStats().textureCount, "URI removed");
    const auto last = attach(*page);
    streamer->RequestMip(last, 0, 80);
    streamer->Update(80);
    streamer.reset();
    page.reset();
    std::printf("[fuzz] streamed page cancellation, replacement and teardown passed\n");
}

// Bulk copies on both sides of the 16 MiB boundary. A large batch of
// small entries and a single large entry both use the large ring. Round
// trips verify the consumer bytes after wrapping and switching banks.
void TestBulkTiers(smvk::ResourceManager& rm, bool benchmark) {
    using Clock = std::chrono::steady_clock;
    const auto check = [](bool ok, const char* message) {
        if (!ok)
            Fail("bulk", 0, "tiers", message);
        ++g_checks;
    };
    constexpr size_t mib = 1024u * 1024u;
    constexpr size_t boundary = 16 * mib;
    using Upload = smvk::UploadStreamer;
    static_assert(Upload::kSmallBulkBytes == boundary);
    constexpr smvk::BufferBulkCopy edge[] = {{0, 0, boundary - 4}, {0, boundary, 4}};
    constexpr smvk::BufferBulkCopy adjacent[] = {
        {4, 0, boundary - 4}, {0, 0, 0}, {0, boundary - 4, 4}};
    static_assert(Upload::PlanBulk(adjacent, 512 * mib).capacity == boundary);
    static_assert(Upload::PlanBulk(adjacent, boundary).bytes == boundary);
    static_assert(Upload::PlanBulk(adjacent, boundary).count == 3);
    static_assert(Upload::PlanBulk(edge, boundary).count == 1);
    static_assert(Upload::PlanBulk(edge, boundary).bytes == boundary - 4);
    static_assert(Upload::PlanBulk(edge, 512 * mib).capacity ==
                  32 * mib); // second start needs padding
    static_assert(Upload::PlanBulk(edge, 512 * mib).bytes == boundary + 4);
    constexpr smvk::BufferBulkCopy exact[] = {{0, 0, boundary}, {0, 0, 0}};
    static_assert(Upload::PlanBulk(exact, 512 * mib).capacity == boundary);
    constexpr smvk::BufferBulkCopy huge[] = {{0, 0, SIZE_MAX}};
    static_assert(Upload::PlanBulk(huge, 512 * mib).capacity == 512 * mib);
    constexpr size_t maxBytes = 64 * mib;
    auto buffer = rm.CreateBuffer(maxBytes, smvk::BufferType_Storage, "bulk boundary");
    check(buffer.valid(), "device allocation");
    std::vector<uint32_t> payload(maxBytes / 4);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = uint32_t(i * 127u + (i >> 7));
    std::vector<uint32_t> result(payload.size());
    static_assert(Upload::PlanBulk(edge, 21 * mib).capacity == 21 * mib);
    static_assert(Upload::PlanBulk(exact, 8 * mib).capacity == 8 * mib);
    static_assert(Upload::PlanBulk({}, 512 * mib).capacity == 0);
    auto* vctx = static_cast<smvk::VulkanResourceManager*>(rm.GetVulkanOpaque());
    auto* uploads = vctx->GetStreamer();
    check(uploads != nullptr, "streamer");
    const bool direct = vctx->buffers_.get(buffer)->isMappable();
    const auto initial = uploads->bulkRingBytes();
    const auto initialTotals = rm.GetUploadRingMemory();
    check(initialTotals.frameBytes != 0 && initialTotals.compactBytes >= initial[0] &&
              initialTotals.largeBytes >= initial[1],
          "published staging capacities");
    const auto largeCapacity = tour::config::Runtime().bulkRingCapacity;
    const bool twoBanks = largeCapacity > boundary;
    const auto expectedLarge = [&](size_t request) {
        return std::max<VkDeviceSize>(
            initial[1],
            std::clamp(request, tour::config::Runtime().bulkRingInitial, largeCapacity));
    };
    const smvk::BufferBulkCopy noData[] = {{0, 0, 0}};
    check(rm.BulkCopyBuffer(buffer,
                            payload.data(),
                            noData,
                            smvk::PipelineStageBit_Transfer,
                            smvk::AccessFlags::TransferRead) &&
              uploads->bulkRingBytes() == initial,
          "empty upload allocated a bank");
    auto upload = [&](size_t bytes, bool split) {
        std::vector<smvk::BufferBulkCopy> copies;
        for (size_t offset = 0; offset < bytes;) {
            const size_t step = std::min(bytes - offset, split ? 256u * 1024u : bytes);
            copies.push_back({offset, offset, step});
            offset += step;
        }
        // Every call has distinct end markers, even on the same destination.
        ++payload.front();
        ++payload[bytes / 4 - 1];
        const auto start = Clock::now();
        check(rm.BulkCopyBuffer(buffer,
                                payload.data(),
                                copies,
                                smvk::PipelineStageBit_Transfer,
                                smvk::AccessFlags::TransferRead),
              "record");
        const auto submitted = Clock::now();
        rm.FlushUploadsLocal();
        rm.WaitForUploads();
        const auto ready = Clock::now();
        check(rm.DownloadDataFromBuffer(buffer, result.data(), bytes) &&
                  std::memcmp(result.data(), payload.data(), bytes) == 0,
              "readback");
        if (benchmark)
            std::printf("[bulk] bytes=%zu entries=%zu record_us=%.2f ready_us=%.2f\n",
                        bytes,
                        copies.size(),
                        std::chrono::duration<double, std::micro>(submitted - start).count(),
                        std::chrono::duration<double, std::micro>(ready - start).count());
    };
    upload(1024 * 1024, true);
    upload(boundary, true);
    const auto exactUsage = uploads->bulkRingBytes();
    if (!direct) {
        check(exactUsage[0] == (twoBanks ? boundary : 0), "compact bank size");
        check(exactUsage[1] == (twoBanks ? initial[1] : largeCapacity),
              "unexpected large bank allocation");
    }
    upload(boundary + 4, true);
    const auto largeUsage = uploads->bulkRingBytes();
    check(largeUsage[0] == exactUsage[0] &&
              largeUsage[1] == (direct ? initial[1] : expectedLarge(32 * mib)),
          "large batch routing");
    const auto current = rm.GetUploadRingMemory();
    check(current.compactBytes == initialTotals.compactBytes + largeUsage[0] - initial[0] &&
              current.largeBytes == initialTotals.largeBytes + largeUsage[1] - initial[1],
          "bulk capacity deltas");
    std::printf("[bulk-rings] direct=%d initial=%llu/%llu exact=%llu/%llu over=%llu/%llu MiB\n",
                int(direct),
                (unsigned long long)(initial[0] / mib),
                (unsigned long long)(initial[1] / mib),
                (unsigned long long)(exactUsage[0] / mib),
                (unsigned long long)(exactUsage[1] / mib),
                (unsigned long long)(largeUsage[0] / mib),
                (unsigned long long)(largeUsage[1] / mib));
    upload(boundary - 4, false);
    upload(boundary + 4, false);
    if (benchmark) {
        for (int i = 0; i < 10; ++i) {
            upload(1 * mib, true);
            upload(64 * mib, true);
            upload(8 * mib, false);
            upload(32 * mib, false);
        }
    }

    const auto beforeWrap = uploads->bulkRingBytes();
    if (!direct && benchmark)
        check(beforeWrap[1] == expectedLarge(64 * mib), "large backing for repeated uploads");
    // Alternate banks and wrap the compact one before a single drain.
    // Use disjoint destinations. Waiting per call would hide staging reuse.
    size_t cursor = 0;
    for (size_t bytes : {boundary / 2, boundary + 4, boundary / 2, size_t(16)}) {
        const smvk::BufferBulkCopy region[] = {{cursor, cursor, bytes}};
        ++payload[cursor / 4];
        check(rm.BulkCopyBuffer(buffer,
                                payload.data(),
                                region,
                                smvk::PipelineStageBit_Transfer,
                                smvk::AccessFlags::TransferRead),
              "alternate");
        cursor += bytes;
    }
    rm.FlushUploadsLocal();
    rm.WaitForUploads();
    check(rm.DownloadDataFromBuffer(buffer, result.data(), cursor) &&
              std::memcmp(result.data(), payload.data(), cursor) == 0,
          "alternating readback");
    check(uploads->bulkRingBytes() == beforeWrap, "unexpected reallocation");
    if (!benchmark) {
        // Submit a large copy, then grow the same producer's backing
        // before any drain. The old backing is live until its transfer
        // retires. With a 64 MiB limit both versions cannot fit together.
        // Hold the GPU behind a known graphics dependency while the CPU
        // records both generations. A watchdog releases it even if a
        // regression introduces a wait in the recording path.
        const bool grow = beforeWrap[1] == 32 * mib && largeCapacity >= 96 * mib;
        const bool fixed = beforeWrap[1] == largeCapacity && largeCapacity >= 96 * mib;
        const bool gate = !direct && (grow || fixed) &&
                          vctx->GetTransferSubmitter() != vctx->GetGraphicsSubmitter();
        const auto device = vctx->VkDeviceHandle();
        VkSemaphore hold = VK_NULL_HANDLE;
        std::promise<void> recorded;
        std::future<bool> signal;
        if (gate) {
            VkSemaphoreTypeCreateInfo typeInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                               nullptr,
                                               VK_SEMAPHORE_TYPE_TIMELINE,
                                               0};
            VkSemaphoreCreateInfo createInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &typeInfo, 0};
            check(vkCreateSemaphore(device, &createInfo, nullptr, &hold) == VK_SUCCESS,
                  "test timeline creation");
            signal = std::async(std::launch::async, [device, hold, done = recorded.get_future()] {
                const bool onTime =
                    done.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
                VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, hold, 1};
                return vkSignalSemaphore(device, &si) == VK_SUCCESS && onTime;
            });
            vctx->NotifyGraphicsSubmit(hold, 1);
        }
        cursor = 0;
        // Fill the compact bank, then fit a small table in the free tail of
        // the large bank while both transfers are held. Waiting for compact
        // reuse would trip the watchdog. A final large table forces growth
        // when enabled, testing the lifetime of the borrowed tail as well.
        const size_t second = gate ? boundary + 4 : 2 * boundary + 4;
        for (size_t bytes :
             {boundary + 4, gate ? boundary : mib, gate ? 8 * mib : size_t{0}, second}) {
            if (!bytes)
                continue;
            ++payload[cursor / 4];
            const smvk::BufferBulkCopy region[] = {{cursor, cursor, bytes}};
            check(rm.BulkCopyBuffer(buffer,
                                    payload.data(),
                                    region,
                                    smvk::PipelineStageBit_Transfer,
                                    smvk::AccessFlags::TransferRead),
                  "grow");
            cursor += bytes;
        }
        const auto fence = rm.FlushUploadsTracked();
        if (gate) {
            const auto last = uploads->lastTransferPoint();
            uint64_t counter = 0;
            const bool waiting =
                last.valid() &&
                vkGetSemaphoreCounterValue(device, last.semaphore, &counter) == VK_SUCCESS &&
                counter < last.value;
            const auto held = rm.GetUploadRingMemory();
            const bool fencePending = !rm.UploadsRetired(fence);
            recorded.set_value();
            check(signal.get() && waiting && fencePending,
                  "expected outstanding, non-blocking transfer");
            if (grow) {
                check(held.retiringBytes >= 32 * mib && held.largeBytes >= 64 * mib,
                      "old and new backing accounted separately");
                check(uploads->bulkRingBytes()[1] == 64 * mib, "overlap growth");
            } else {
                check(uploads->bulkRingBytes() == beforeWrap, "fixed tail must not grow");
            }
            vctx->NotifyGraphicsSubmit(VK_NULL_HANDLE, 0);
        }
        rm.WaitForUploads();
        check(rm.UploadsRetired(fence), "drain retired tracked transfers and acquires");
        if (gate) {
            check(rm.GetUploadRingMemory().retiringBytes == 0, "drain released previous backing");
            vkDestroySemaphore(device, hold, nullptr);
            std::puts(grow ? "[bulk-rings] recorded across growth with transfers held"
                           : "[bulk-rings] reused fixed tail with transfers held");
        }
        check(rm.DownloadDataFromBuffer(buffer, result.data(), cursor) &&
                  std::memcmp(result.data(), payload.data(), cursor) == 0,
              "grow with outstanding large copy");
    }
}

// Bulk tables commonly contain thousands of regions, including padding,
// holes and shorter final entries. Two tables are recorded before a drain.
// Check all destination bytes including sentinels outside the copies.
void TestBulkTables(smvk::ResourceManager& rm, bool benchmark) {
    using Clock = std::chrono::steady_clock;
    const auto require = [](bool ok) {
        if (!ok)
            Fail("bulk", 0, "table", "staging or readback");
        ++g_checks;
    };
    const size_t count = benchmark ? 5730 : 259;
    const auto run =
        [&](const char* name, size_t stride, size_t bytes, bool reverse, bool pairs = false) {
            const size_t slice = count * stride;
            auto buffer = rm.CreateBuffer(2 * slice, smvk::BufferType_Storage, "bulk tables");
            require(buffer.valid());
            std::vector<uint32_t> payload(slice / 4);
            for (size_t i = 0; i < payload.size(); ++i)
                payload[i] = uint32_t(i * 193u + (i >> 7));
            const auto send = [&](const void* src, std::span<const smvk::BufferBulkCopy> regions) {
                require(rm.BulkCopyBuffer(buffer,
                                          src,
                                          regions,
                                          smvk::PipelineStageBit_Transfer,
                                          smvk::AccessFlags::TransferRead));
            };
            std::vector<uint32_t> expected(2 * slice / 4, 0xFEEDFACEu);
            std::vector<uint32_t> result(expected.size());
            const smvk::BufferBulkCopy clear[] = {{0, 0, slice}, {slice, slice, slice}};
            send(expected.data(), clear);
            rm.WaitForUploads();

            std::vector<smvk::BufferBulkCopy> tables[2];
            for (size_t bank = 0; bank < 2; ++bank) {
                for (size_t i = 0; i < count; ++i) {
                    const size_t src = (count - 1 - i) * stride;
                    // Paired rows touch, then leave a gap before the next pair.
                    const size_t gap = pairs && i % 2 ? stride - bytes : 0;
                    const size_t dst = bank * slice + (reverse ? count - 1 - i : i) * stride - gap;
                    if (i % 31 == 17)
                        tables[bank].push_back({src, dst, 0});
                    tables[bank].push_back({src, dst, bytes});
                }
            }
            for (int pass = 0; pass < (benchmark ? 11 : 1); ++pass) {
                for (size_t i = 0; i < count; ++i)
                    payload[i * stride / 4] ^= 0x9E3779B9u + uint32_t(pass);
                const auto start = Clock::now();
                for (size_t bank = 0; bank < 2; ++bank) {
                    payload.front() = uint32_t(pass * 2 + bank + 1);
                    send(payload.data(), tables[bank]);
                }
                const auto submitted = Clock::now();
                rm.WaitForUploads();
                const auto ready = Clock::now();
                for (size_t bank = 0; bank < 2; ++bank) {
                    payload.front() = uint32_t(pass * 2 + bank + 1);
                    for (const auto& region : tables[bank])
                        std::memcpy(expected.data() + region.dstOffset / 4,
                                    payload.data() + region.srcOffset / 4,
                                    region.size);
                }
                require(rm.DownloadDataFromBuffer(buffer, result.data(), 2 * slice) &&
                        result == expected);
                if (benchmark)
                    std::printf(
                        "[bulk-table] layout=%s pass=%d entries=%zu bytes=%zu "
                        "record_us=%.2f ready_us=%.2f\n",
                        name,
                        pass,
                        2 * count,
                        2 * count * bytes,
                        std::chrono::duration<double, std::micro>(submitted - start).count(),
                        std::chrono::duration<double, std::micro>(ready - start).count());
            }
        };
    run("packed", 64, 64, false);
    run("indices", 60, 60, false);
    run("sparse", 64, 60, false);
    run("reverse", 64, 60, true);
    if (!benchmark)
        run("mixed", 64, 60, false, true);
    if (benchmark) {
        run("positions", 1276, 1276, false);
        run("meshes", 1280, 1276, false);
        run("shading", 3072, 3072, false);
        run("large", 3072, 3068, false);
    }
}

// Opt-in queue-pressure test. One wait per burst, never between tables.
// Every table has a distinct first word to expose early staging reuse.
void BenchmarkBulkBursts(smvk::ResourceManager& rm) {
    using Clock = std::chrono::steady_clock;
    const auto require = [](bool ok) {
        if (!ok)
            Fail("bulk", 0, "burst", "staging or readback");
    };
    constexpr size_t mib = 1024u * 1024u;
    auto buffer = rm.CreateBuffer(512 * mib, smvk::BufferType_Storage, "bulk burst");
    require(buffer.valid());
    auto* vctx = static_cast<smvk::VulkanResourceManager*>(rm.GetVulkanOpaque());
    auto* uploads = vctx->GetStreamer();
    require(uploads != nullptr);
    std::vector<uint32_t> payload(64 * mib / 4);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = uint32_t(i * 193u + (i >> 7));
    std::vector<uint32_t> result(payload.size());
    const auto us = [](auto duration) {
        return std::chrono::duration<double, std::micro>(duration).count();
    };
    uint32_t serial = 0;
    for (size_t width : {32u, 64u, 512u}) {
        for (int rep = 0; rep < (width == 512 ? 3 : 6); ++rep) {
            double peak = 0, peakCompact = 0;
            size_t cursor = 0;
            const auto before = serial;
            smvk::BufferBulkCopy entries[8]{};
            const auto send = [&](size_t bytes, size_t count) {
                for (size_t i = 0; i < count; ++i) {
                    entries[i] = {0, cursor, bytes};
                    cursor += bytes;
                }
                payload[0] = ++serial;
                const auto t = Clock::now();
                require(rm.BulkCopyBuffer(buffer,
                                          payload.data(),
                                          {entries, count},
                                          smvk::PipelineStageBit_Transfer,
                                          smvk::AccessFlags::TransferRead));
                auto& worst = bytes == mib ? peakCompact : peak;
                worst = std::max(worst, us(Clock::now() - t));
            };
            const auto t0 = Clock::now();
            if (width == 512) {
                send(64 * mib, 8);
            } else {
                for (int i = 0; i < 8; ++i) {
                    send(width * mib, 1);
                    if (width == 32)
                        send(mib, 1);
                }
            }
            const auto submitted = Clock::now();
            rm.FlushUploadsLocal();
            rm.WaitForUploads();
            const auto ready = Clock::now();
            const auto sizes = uploads->bulkRingBytes();
            std::printf("[burst] width=%zu rep=%d total=%zu compact=%llu large=%llu record_us=%.2f "
                        "ready_us=%.2f peak_us=%.2f compact_peak_us=%.2f\n",
                        width,
                        rep,
                        cursor / mib,
                        (unsigned long long)(sizes[0] / mib),
                        (unsigned long long)(sizes[1] / mib),
                        us(submitted - t0),
                        us(ready - t0),
                        peak,
                        peakCompact);
            // Verify every byte after stopping both clocks, including
            // different markers in each table of a back-to-back burst.
            size_t offset = 0;
            uint32_t expected = before;
            const auto verify = [&](size_t bytes, size_t count) {
                payload[0] = ++expected;
                for (size_t i = 0; i < count; ++i) {
                    require(rm.DownloadDataFromBuffer(buffer, result.data(), bytes, offset));
                    require(std::memcmp(result.data(), payload.data(), bytes) == 0);
                    offset += bytes;
                }
            };
            if (width == 512) {
                verify(64 * mib, 8);
            } else {
                for (int i = 0; i < 8; ++i) {
                    verify(width * mib, 1);
                    if (width == 32)
                        verify(mib, 1);
                }
            }
            require(offset == cursor && expected == serial);
        }
    }
}

void TestDistrictIndex() {
    // Large signed grid, a multi-cell district and an oversized AABB.
    constexpr uint32_t count = 100003;
    std::vector<uint8_t> bytes(12 + size_t(count) * tour::WorldManifestView::kRowBytes);
    tour::WorldManifestView manifest{bytes, count};
    const auto set = [&](uint32_t i, glm::vec3 lo, glm::vec3 hi) {
        auto* p = bytes.data() + 12 + size_t(i) * manifest.kRowBytes + 8;
        std::memcpy(p, &lo.x, 12);
        std::memcpy(p + 12, &hi.x, 12);
    };
    for (uint32_t i = 1; i < count - 2; ++i) {
        glm::vec3 lo{float(int(i % 500) - 250) * 128.f, 0, float(int(i / 500) - 100) * 128.f};
        set(i, lo, lo + glm::vec3{88, 10, 78});
    }
    set(count - 2, {-350, -1, -64}, {128, 1, 200});
    set(count - 1, {-40000, -1, -40000}, {40000, 1, 40000});
    const tour::DistrictIndex index(manifest, 0);
    std::vector<uint32_t> ids, expected;
    const auto check = [](bool ok) {
        if (!ok)
            Fail("district", 0, "index", "incorrect broad phase");
        ++g_checks;
    };
    check(index.Region({-1, 0, -1}) == index.Region({-255, 0, -255}));
    for (const float radius : {0.f, 1.f, 256.f, 280.f, 40000.f}) {
        for (auto eye : {glm::vec3(-128, 0, -128), glm::vec3(0), glm::vec3(2301, 50, -812)}) {
            const auto inside = [&](uint32_t i) {
                glm::vec3 lo, hi;
                manifest.Aabb(i, lo, hi);
                const auto d = eye - glm::clamp(eye, lo, hi);
                return glm::dot(d, d) <= radius * radius;
            };
            index.Query(eye, radius, ids);
            if (radius < 300)
                check(ids.size() < 80);
            std::erase_if(ids, [&](uint32_t i) { return !inside(i); });
            expected.clear();
            for (uint32_t i = 1; i < count; ++i)
                if (inside(i))
                    expected.push_back(i);
            check(ids == expected);
        }
    }
    std::printf("[district-index] rows=%u exact=15/15 local_candidates<80\n", count);
}

void TestDistrictRanges(smvk::ResourceManager& rm) {
    constexpr size_t mib = 1024 * 1024;
    constexpr size_t slice = 8 * mib;
    constexpr size_t bytes = 272 * mib;
    const auto check = [](bool ok) {
        if (!ok)
            Fail("district", 0, "ranges", "incorrect transfer");
        ++g_checks;
    };
    auto dst = rm.CreateBuffer(bytes, smvk::BufferType_Storage, "district range benchmark");
    check(dst.valid());
    std::vector<uint32_t> src(bytes / 4), observed(slice / 4);
    for (size_t i = 0; i < src.size(); ++i)
        src[i] = uint32_t(i * 193u + (i >> 7));
    for (int rep = 0; rep < 3; ++rep) {
        tour::GeometryCopyQueue queue;
        // A slice cuts across rows AND between tables, including the tail.
        size_t cursor = 0;
        for (size_t end : {113 * mib + 12, bytes}) {
            std::vector<smvk::BufferBulkCopy> rows;
            while (cursor < end) {
                const size_t n = std::min(end - cursor, size_t(13 * mib + 4));
                rows.push_back({cursor, cursor, n});
                cursor += n;
            }
            queue.Append(dst,
                         src.data(),
                         std::move(rows),
                         smvk::PipelineStageBit_Transfer,
                         smvk::AccessFlags::TransferRead);
        }
        std::vector<double> timings;
        smvk::ResourceManager::UploadFence point{};
        for (size_t offset = 0; offset < bytes; offset += slice) {
            src[offset / 4] ^= 0x1234abcdu;
            size_t budget = slice;
            const auto t = std::chrono::steady_clock::now();
            const auto complete = queue.Submit(rm, budget);
            point = rm.FlushUploadsTracked();
            timings.push_back(
                std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t)
                    .count());
            check(budget == 0 && complete == (offset + slice == bytes));
        }
        rm.WaitForUploads();
        check(rm.UploadsRetired(point));
        for (size_t offset = 0; offset < bytes; offset += slice)
            check(rm.DownloadDataFromBuffer(dst, observed.data(), slice, offset) &&
                  std::memcmp(observed.data(), src.data() + offset / 4, slice) == 0);
        const auto first = timings.front();
        std::sort(timings.begin(), timings.end());
        std::printf("[range-run] rep=%d MiB=272 slices=%zu first_us=%.2f median_us=%.2f "
                    "p95_us=%.2f max_us=%.2f readback=ok\n",
                    rep,
                    timings.size(),
                    first,
                    timings[17],
                    timings[32],
                    timings.back());
    }
}

std::vector<uint8_t> DistrictTexture(uint32_t side) {
    ktxTextureCreateInfo ci{};
    ci.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
    ci.baseWidth = ci.baseHeight = side;
    ci.baseDepth = ci.numLayers = ci.numFaces = ci.numLevels = 1;
    ci.numDimensions = 2;
    ktxTexture2* raw{};
    std::vector<uint8_t> encoded;
    if (ktxTexture2_Create(&ci, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &raw) != KTX_SUCCESS)
        return {};
    std::memset(raw->pData, 115, raw->dataSize);
    if (ktxTexture2_DeflateZstd(raw, 3) == KTX_SUCCESS)
        tour::WriteKtx2Blob(*raw, encoded);
    ktxTexture_Destroy(ktxTexture(raw));
    return encoded;
}

// A real in-memory multi-scene cook, including the production CPU decoder,
// static vertex/index heaps, merge and camera admission. No asset files.
void TestDistrictStandby(smvk::ResourceManager& rm, bool benchmark, bool probe = false) {
    using Clock = std::chrono::steady_clock;
    const auto check = [](bool ok, const char* message) {
        if (!ok)
            Fail("district", 0, "standby", message);
        ++g_checks;
    };
    auto make = [&](const char* uri, float x) {
        auto page = std::make_unique<tour::WorldPage>(nullptr);
        page->SetOfflineMode(true);
        tour::MeshData mesh;
        const unsigned int triangles = benchmark ? 16000 : 1;
        mesh.vertices.resize(triangles * 3);
        mesh.indices.resize(triangles * 3);
        for (unsigned int i = 0; i < triangles * 3; ++i) {
            mesh.indices[i] = i;
            mesh.vertices[i].pos = {x + float(i % 3 == 1), 0.0f, float(i % 3 == 2)};
            mesh.vertices[i].normal = {0, 1, 0};
        }
        mesh.aabbMin = {x, 0, 0};
        mesh.aabbMax = {x + 1, 0, 1};
        const auto m = page->UploadMesh(mesh);
        page->RegisterMeshUri(uri, m);
        const int node = tour::addNode(page->m_hierarchy, -1, 0);
        tour::SetMesh(page->m_hierarchy, node, m.index());
        tour::MarkSubtreeStatic(page->m_hierarchy, node);
        return page;
    };
    std::string err;
    const std::string dependency = "textures/district.ktx2";
    auto image = [&]() {
        auto entry = make("mesh#entry", 0);
        auto west = make("mesh#west", -100);
        auto east = make("mesh#east", 100);
        if (probe) {
            tour::MaterialCreateInfo info{};
            info.baseColorTexture = smvk::TextureHandle::Mint(west->AllocOfflineTextureId());
            check(west->RegisterTextureUri(dependency, info.baseColorTexture), "dependency");
            auto material = west->CreateMaterial(info);
            check(west->RegisterMaterialUri("west#mat", material), "material");
            tour::SetMaterial(west->m_hierarchy, 0, material.index());
            // Two 4 MiB images fill a worker batch. A third exercises the
            // continuation while the GPU owner retains the partially staged page.
            for (int j = 0; j < 3; ++j) {
                std::string uri = "textures/east" + std::to_string(j) + ".ktx2";
                info.baseColorTexture = smvk::TextureHandle::Mint(east->AllocOfflineTextureId());
                check(east->RegisterTextureUri(uri, info.baseColorTexture), "embedded URI");
                east->SetTextureSource(uri, DistrictTexture(j == 2 ? 1 : 1024));
                material = east->CreateMaterial(info);
                check(east->RegisterMaterialUri("east#" + std::to_string(j), material),
                      "embedded material");
                int node = j == 0 ? 0 : tour::addNode(east->m_hierarchy, -1, 0);
                tour::SetMaterial(east->m_hierarchy, node, material.index());
            }
        }
        tour::PakWriter writer;
        if (!smvk::SerializeClusters({entry.get(), west.get(), east.get()},
                                     {"entry", "west", "east"},
                                     writer,
                                     nullptr,
                                     &err,
                                     &dependency,
                                     probe ? 1 : 0))
            Fail("cook", 0, "standby", err.c_str());
        return tour::PakImage::FromMemory(
            std::make_shared<const std::vector<uint8_t>>(writer.Finalize()));
    }();
    auto backend = tour::PakBackend::Open(image, "test", err);
    check(bool(backend), "backend");
    const auto manifest = tour::ReadWorldManifest(backend->Reader(), &err);
    check(manifest && manifest->sceneCount == 3, "manifest");
    auto world = std::make_unique<tour::World>();
    world->LoadPageFromPak(rm, backend->Reader(), 0, nullptr, image, nullptr);
    rm.FlushUploads();
    rm.WaitForUploads();
    world->ResolveAndFixup_pages();
    tour::TextureStreamer textures(rm);
    auto session = std::make_shared<int>(0);
    std::weak_ptr<int> resolverLifetime = session;
    const auto owner = std::this_thread::get_id();
    std::atomic<unsigned> callbacks{0};
    std::promise<void> fetching, resume;
    tour::DistrictTextureReader external = [&, session](const std::string& uri) {
        if (uri != dependency || owner == std::this_thread::get_id())
            throw std::runtime_error("dependency must be fetched on the CPU decoder");
        if (++callbacks == 1) {
            fetching.set_value();
            resume.get_future().wait();
        }
        return DistrictTexture(1);
    };
    tour::ScenePageStreamer stream(*world, backend, rm, &textures, external, *manifest, 0);
    session.reset();
    external = {};
    check(!resolverLifetime.expired(), "resolver outlives loader");
    stream.SetRadiusMeters(10);
    stream.SetMaxLoadedMeshes(2);
    const glm::vec3 west{-100, 0, 0}, east{100, 0, 0}, away{};
    bool first = true;
    auto visit = [&](glm::vec3 eye, uint32_t wanted) {
        const auto start = Clock::now();
        double enqueueUs = 0, peakPollUs = 0, foldUs = 0;
        size_t polls = 0;
        do {
            const auto before = Clock::now();
            stream.Tick(eye);
            const auto cost =
                std::chrono::duration<double, std::micro>(Clock::now() - before).count();
            if (polls++ == 0)
                enqueueUs = cost;
            if (stream.SceneLoaded(wanted)) {
                foldUs = cost;
                break;
            }
            peakPollUs = std::max(peakPollUs, cost);
            if (Clock::now() - start > std::chrono::seconds(10))
                break;
            std::this_thread::yield();
        } while (true);
        check(stream.SceneLoaded(wanted) && world->pages.size() == 2, "admit");
        const auto published = Clock::now();
        rm.FlushUploads();
        rm.WaitForUploads();
        const auto us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
        if (first && benchmark) {
            const auto cpu = std::chrono::duration<double, std::micro>(published - start).count();
            std::printf("[cold-district] ticks=%zu enqueue_us=%.2f max_pending_tick_us=%.2f "
                        "publish_tick_us=%.2f to_publish_us=%.2f drain_us=%.2f\n",
                        polls,
                        enqueueUs,
                        peakPollUs,
                        foldUs,
                        cpu,
                        us - cpu);
        }
        first = false;
        return us;
    };
    if (probe) {
        auto& arena = smvk::staticVertexFmtHeap.m_staticVertexBlock;
        const auto initial = arena.Used();
        stream.Tick(west);
        check(fetching.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
              "dependency decode started");
        rm.FlushUploads();
        check(stream.SceneDispatched(1) && arena.Used() == initial && world->pages.size() == 1,
              "no carve or publication while worker is in resolver");
        resume.set_value();
        stream.SetUploadBudgetBytes(20);
        stream.SetStandbyLimit(0);
        const auto firstSlice = [&] {
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            do {
                stream.Tick(west);
                // Emulate frame submission while decoding is in progress.
                rm.FlushUploads();
                std::this_thread::yield();
            } while (!stream.LastUploadBytes() && Clock::now() < deadline);
            check(stream.LastUploadBytes() == 20 && stream.SceneDispatched(1) &&
                      !stream.SceneLoaded(1) && arena.Used() > initial,
                  "private partial upload");
        };
        firstSlice();
        stream.Tick(away);
        check(!stream.SceneLoaded(1) && !stream.SceneDispatched(1) && !stream.SceneStandby(1) &&
                  stream.CancelledCount() == 1,
              "cancel after first range");
        firstSlice();
        stream.RequestReset();
        stream.Tick(west);
        check(stream.CancelledCount() == 2 && !stream.SceneLoaded(1) && stream.SceneDispatched(1),
              "reset reissues the same scene");
        size_t bytes = 0, slices = 0;
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        do {
            stream.Tick(west);
            check(stream.LastUploadBytes() <= 20, "shared budget respected");
            bytes += stream.LastUploadBytes();
            slices += stream.LastUploadBytes() != 0;
            rm.FlushUploads();
            std::this_thread::yield();
        } while (!stream.SceneLoaded(1) && Clock::now() < deadline);
        check(stream.SceneLoaded(1) && callbacks.load() == 3 && slices == 5 && bytes == 100,
              "only final ranges publish and resolve");
        rm.WaitForUploads();
        const auto& page = *world->pages.back();
        const auto mesh = page.FindMeshByUri("mesh#west");
        check(mesh && !mesh->empty(), "published mesh");
        std::array<glm::vec3, 3> positions{};
        check(rm.DownloadDataFromBuffer(smvk::staticVertexFmtHeap.m_staticVertexPosBuffer,
                                        positions.data(),
                                        sizeof(positions),
                                        page.GetMeshHeapVertexBase(*mesh) * sizeof(glm::vec3)) &&
                  positions[0].x == -100 && positions[1].x == -99 && positions[2].z == 1,
              "split range readback");
        const auto texture = page.FindTextureByUri(dependency);
        const auto mat = page.FindMaterialByUri("west#mat");
        check(texture && mat &&
                  page.materials.get(*mat)->values.textures[0] == int32_t(texture->index()),
              "material rebound after texture upload");
        std::printf("[district-overlap] decoder=worker upload=main cancelled=2 slices=%zu "
                    "bytes=%zu readback=ok\n",
                    slices,
                    bytes);
        stream.SetUploadBudgetBytes(4 * 1024 * 1024);
        visit(east, 2);
        check(world->pages.back()->textures.numObjects() == 3, "three embedded images");
        for (int i = 0; i < 3; ++i) {
            const auto& p = *world->pages.back();
            auto t = p.FindTextureByUri("textures/east" + std::to_string(i) + ".ktx2");
            auto m = p.FindMaterialByUri("east#" + std::to_string(i));
            check(t && m && p.materials.get(*m)->values.textures[0] == int32_t(t->index()),
                  "embedded material rebound");
        }
        std::printf("[district-texture] embedded=3 external=1 continuation=ok\n");
        stream.Tick(away);
        stream.SetRadiusMeters(200);
        stream.SetUploadBudgetBytes(100);
        stream.Tick(away, {-1, 0, 0});
        const auto waitReady = [&] {
            auto stop = Clock::now() + std::chrono::seconds(10);
            while (stream.ReadyCount() < 2 && Clock::now() < stop)
                std::this_thread::yield();
            check(stream.ReadyCount() == 2, "both candidates ready");
        };
        waitReady();
        stream.Tick(away, {1, 0, 0});
        check(!stream.SceneLoaded(1) && !stream.SceneLoaded(2) && stream.LastUploadBytes() == 96,
              "camera turn reprioritized east before west");
        stream.RequestReset();
        stream.Tick(away, {});
        stream.SetViewDirection({});
        waitReady();
        stream.Tick({-10, 0, 0});
        check(stream.SceneLoaded(1) && !stream.SceneLoaded(2),
              "nearest bounds first at equal priority");
        std::printf("[page-cases] camera_turn=ok nearest=ok\n");
        return;
    }
    const auto firstUs = visit(west, 1);
    auto* original = world->pages.back().get();
    const auto verts = [] { return smvk::staticVertexFmtHeap.m_staticVertexBlock.Used(); };
    const auto indices = [] { return smvk::staticVertexFmtHeap.m_staticIndexBlock.Used(); };
    const auto resident = verts(), residentIndex = indices();
    check(stream.Tick(away) && stream.SceneStandby(1) && !stream.SceneLoaded(1) &&
              world->drawItems.size() == 1 && world->pages.size() == 1 &&
              world->StreamMeshCount() == 1,
          "hidden, no registration");
    check(verts() == resident && indices() == residentIndex, "ranges kept");
    stream.SetMaxLoadedMeshes(1);
    check(!stream.Tick(west) && stream.SceneStandby(1), "hit respects mesh admission");
    stream.SetMaxLoadedMeshes(2);
    const auto oldLimit = world->m_hierarchy.nodeSlotBudget;
    world->m_hierarchy.nodeSlotBudget = 1;
    check(!stream.Tick(west) && stream.SceneStandby(1), "hit respects node budget");
    world->m_hierarchy.nodeSlotBudget = oldLimit;
    check(stream.Tick(west) && stream.StandbyHits() == 1 && !stream.SceneDispatched(1) &&
              world->pages.back().get() == original && world->drawItems.size() == 2,
          "return without reload");
    check(verts() == resident && indices() == residentIndex, "no additional carve");
    const auto names = world->m_hierarchy.nodeNames.size();
    stream.SetStandbyLimit(1);
    visit(east, 2);
    check(stream.SceneStandby(1) && world->meshLocations.size() == 2, "slot reuse");
    visit(west, 1);
    check(stream.SceneStandby(2) && stream.StandbyHits() == 2, "round trip");
    check(world->m_hierarchy.nodeNames.size() == names, "name storage reused");
    stream.SetMaxLoadedVertices(1);
    stream.Tick(west);
    check(stream.StandbyCount() == 0 && stream.StandbyEvictions() == 1 && stream.SceneLoaded(1),
          "evict under pressure");
    stream.SetMaxLoadedVertices(0);
    stream.Tick(away);
    stream.RequestReset();
    stream.Tick(away);
    check(!stream.StandbyCount() && world->pages.size() == 1, "reset flush");
    visit(west, 1);
    auto& parked = *world->pages.back();
    smvk::ImageCreateInfo ci{};
    ci.type = smvk::ImageType::Image2D;
    ci.extent = {1, 1, 1};
    ci.format = smvk::Format::RGBA8_UNorm;
    ci.usage = smvk::ImageUsage::Sampled;
    ci.name = "district texture";
    auto holder = rm.CreateTexture(ci, nullptr);
    textures.TrackPage(parked);
    check(
        textures.RegisterExisting(
            holder, manifest->bytes.data(), manifest->bytes.size(), "standby-only", 1, 1, 1, 1, 0),
        "resident tail");
    parked.textures.create(std::move(holder));
    stream.Tick(away);
    check(stream.SceneStandby(1) && textures.GetStats().textureCount == 1, "retain tail");
    auto config = textures.GetConfig();
    config.budgetBytes = 1;
    textures.SetConfig(config);
    stream.Tick(away);
    check(!stream.StandbyCount() && !textures.GetStats().textureCount &&
              !textures.PageCachePressure(),
          "texture pressure reclaims registration");
    visit(west, 1);
    world->pages.back()->textures.create(rm.CreateTexture(ci, nullptr));
    stream.Tick(away);
    check(!stream.StandbyCount(), "never retain unbudgeted images");
    // A page outside the latest interest must never consume the next slice.
    stream.Tick(east);
    check(stream.SceneDispatched(2), "requested east");
    stream.Tick(away);
    check(!stream.SceneDispatched(2) && !stream.SceneStandby(2) && !stream.SceneLoaded(2),
          "drop obsolete worker completion");
    visit(east, 2);
    if (benchmark) {
        for (unsigned limit : {0u, 1u, 1u, 0u}) {
            stream.SetStandbyLimit(limit);
            visit(west, 1);
            visit(east, 2);
            const auto prior = stream.StandbyHits();
            std::vector<double> samples;
            for (int i = 0; i < 40; ++i)
                samples.push_back(i % 2 ? visit(east, 2) : visit(west, 1));
            const auto hits = stream.StandbyHits() - prior;
            check(hits == (limit ? samples.size() : 0), "verified returns");
            check(world->m_hierarchy.nodeNames.size() == names, "steady name storage");
            std::sort(samples.begin(), samples.end());
            std::printf("[standby] pages=%u hits=%zu first_us=%.2f p50_us=%.2f p95_us=%.2f "
                        "p99_us=%.2f page_bytes=%zu\n",
                        limit,
                        size_t(hits),
                        firstUs,
                        samples[19],
                        samples[37],
                        samples[39],
                        sizeof(tour::WorldPage));
        }
    }
    stream.SetStandbyLimit(0);
    stream.Tick(away);
    check(!stream.StandbyCount(), "retention disabled");
    std::printf("[fuzz] district standby, pressure and re-entry passed\n");
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const uint64_t seedEnv = std::strtoull(
        std::getenv("TOURMALINE_FUZZ_SEED") ? std::getenv("TOURMALINE_FUZZ_SEED") : "0",
        nullptr,
        0);
    g_seed = seedEnv ? seedEnv : 0x7AB5EED1ull;
    const uint32_t iters =
        std::getenv("TOURMALINE_FUZZ_ITERS")
            ? (uint32_t)std::strtoul(std::getenv("TOURMALINE_FUZZ_ITERS"), nullptr, 0)
            : 400;

    std::printf(
        "[fuzz] retirement soak: seed %llu, %u iterations\n", (unsigned long long)g_seed, iters);

    // Offscreen context: the RMI core currently REQUIRES a window (the
    // surface-based device pick + queue selection - the old "window may be
    // nullptr for headless" header comment was aspirational;
    // CreateVulkanCoreWithWindow asserts it). A HIDDEN 64x64 window gives
    // the RM its surface; the fuzzer never creates a Swapchain - the
    // retirement system needs no presentation, and the fuzzer plays the
    // swapchain's role in the retirement contract itself.
    std::printf("[fuzz] stage: SDL window...\n");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("FAIL setup: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* window =
        SDL_CreateWindow("retirement fuzz", 64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
    if (!window) {
        std::printf("FAIL setup: SDL_CreateWindow: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    // volk's instance table must be loaded BEFORE any vk* call (the App
    // does this ahead of its RM ctor; without it vkCreateInstance resolves
    // to a null function pointer - the first fuzz runs AV'd exactly there).
    if (volkInitialize() != VK_SUCCESS) {
        std::printf("FAIL setup: volkInitialize\n");
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    // Release the Vulkan surface before its native window, even on setup failure.
    const std::unique_ptr<SDL_Window, void (*)(SDL_Window*)> host(window, [](SDL_Window* w) {
        SDL_DestroyWindow(w);
        SDL_Quit();
    });
    std::printf("[fuzz] stage: ResourceManager ctor...\n");
    smvk::ResourceManager rm(window);
    std::printf("[fuzz] stage: AllocateStaticVertexFmt...\n");
    tour::AllocateStaticVertexFmt(rm);
    // HEAP-allocated: the cluster carries several inline-storage pools and
    // is far too large for the default stack (the engine always owns
    // clusters by pointer too).
    std::printf("[fuzz] stage: WorldPage ctor...\n");
    auto cluster = std::make_unique<tour::WorldPage>(&rm);
    auto* vctx = static_cast<smvk::VulkanResourceManager*>(rm.GetVulkanOpaque());
    const VkDevice dev = vctx->VkDeviceHandle();

    TestStreamedPageRetirement(rm);
    if (argc > 1 && std::strcmp(argv[1], "--bench-rings") == 0) {
        TestBulkTiers(rm, true);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--bench-bursts") == 0) {
        BenchmarkBulkBursts(rm);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--bench-tables") == 0) {
        TestBulkTables(rm, true);
        return 0;
    }
    TestDistrictIndex();
    if (argc > 1 && std::strcmp(argv[1], "--bench-district-ranges") == 0) {
        TestDistrictRanges(rm);
        return 0;
    }
    if (argc <= 1 || std::strcmp(argv[1], "--probe-page-overlap") == 0) {
        TestDistrictStandby(rm, false, true);
        if (argc > 1)
            return 0;
    }
    TestDistrictStandby(rm, argc > 1 && std::strcmp(argv[1], "--bench-pages") == 0);

    TestBulkTiers(rm, false);
    TestBulkTables(rm, false);

    // Resize stress can fill the image-view shard before the image or
    // bindless shard. A failed view must not leak a parent reference or
    // publish a slot referencing the empty handle. No timeline yet, so
    // releasing a view here also exercises immediate capacity recovery.
    {
        smvk::ImageCreateInfo ci{};
        ci.type = smvk::ImageType::Image2D;
        ci.extent = {4, 4, 1};
        ci.format = smvk::Format::RGBA16_Float;
        ci.usage = smvk::ImageUsage::Sampled;
        ci.name = "fuzz view pressure";
        auto image = rm.CreateImage(ci, nullptr);
        if (image.empty())
            Fail("setup", 0, "view shard", "image allocation failed");
        smvk::ImageViewCreateInfo info{};
        info.viewType = smvk::ImageViewType::View2D;
        info.subresourceRange = {smvk::ImageAspect::Color, 0, 1, 0, 1};
        std::vector<smvk::Holder<smvk::ImageViewHandle>> views;
        while (vctx->imageViews_.canCreate()) {
            auto view = rm.CreateImageView(image, info);
            if (view.empty())
                Fail("setup", 0, "view shard", "premature refusal");
            views.push_back(std::move(view));
        }
        const auto* parent = vctx->images_.get(image);
        if (!parent || views.empty())
            Fail("setup", 0, "view shard", "empty pool");
        const auto live = parent->liveViewCount;
        auto refused = rm.CreateImageView(image, info);
        if (!refused.empty() || parent->liveViewCount != live ||
            !rm.CreateBindlessImage(refused, smvk::ImageLayout::ShaderReadOnlyOptimal).empty())
            Fail("setup", 0, "view shard", "view overflow published resources");
        views.pop_back();
        if (rm.CreateImageView(image, info).empty())
            Fail("setup", 0, "view shard", "slot not recovered");
    }

    VkSemaphoreTypeCreateInfo semType{
        VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo semCi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &semType, 0};
    VkSemaphore gpuTimeline = VK_NULL_HANDLE;
    if (vkCreateSemaphore(dev, &semCi, nullptr, &gpuTimeline) != VK_SUCCESS) {
        std::printf("FAIL setup: timeline semaphore creation\n");
        return 1;
    }

    // No queue submissions while the test alternates a mock graphics point
    // and a reset. An upload worker must never observe half of either pair.
    {
        const auto transfer = vctx->GetStreamer()->lastTransferPoint();
        vctx->NotifyGraphicsSubmit(VK_NULL_HANDLE, 0);
        std::promise<void> start;
        auto ready = start.get_future();
        auto observer = std::async(std::launch::async, [&] {
            start.set_value();
            for (unsigned i = 0; i < 16384; ++i) {
                const auto point = vctx->LastGraphicsPoint();
                if (point.semaphore == VK_NULL_HANDLE
                        ? point.value != 0
                        : point.semaphore != gpuTimeline || point.value != 1)
                    return false;
            }
            return true;
        });
        ready.wait();
        for (unsigned i = 0; i < 8192; ++i) {
            vctx->NotifyGraphicsSubmit(gpuTimeline, 1);
            vctx->NotifyGraphicsSubmit(VK_NULL_HANDLE, 0);
        }
        const auto after = vctx->GetStreamer()->lastTransferPoint();
        if (!observer.get() || vctx->LastGraphicsPoint().valid() || transfer.value != after.value ||
            transfer.semaphore != after.semaphore)
            Fail("graphics", 0, "publication", "inconsistent timeline point");
        ++g_checks;
    }

    FuzzModel& m = g_model;
    std::mt19937_64 rng(g_seed);
    // The content blob for UploadStaticMeshesDirect: sources address
    // packed-SoA stream subranges of one blob by byte offset (all picked
    // strictly in-bounds below).
    std::vector<uint8_t> blob(1u << 20, 0xA5);
    constexpr uint32_t kMaxVerts = 2048;
    constexpr uint32_t kMaxIdx = 4096;

    // Publish the first point up front: retires must key on a real point
    // (a zero value would make DeferDestroy run everything inline).
    m.published = 1;
    vctx->NotifyGraphicsSubmit(gpuTimeline, m.published);
    {
        VkSemaphoreSignalInfo si{
            VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, gpuTimeline, m.published};
        if (vkSignalSemaphore(dev, &si) != VK_SUCCESS)
            Fail("setup", 0, "publish", "initial signal failed");
        m.signaled = m.published;

        // Resizing an unrelated draw buffer must leave a pending copy batched.
        // Destroying the actual destination must still submit and drain it.
        constexpr uint32_t data = 42;
        auto dst = rm.CreateBuffer(sizeof(data), smvk::BufferType_Storage, "fuzz upload");
        auto other = rm.CreateBuffer(sizeof(data), smvk::BufferType_Storage, "fuzz unrelated");
        if (dst.empty() || other.empty())
            Fail("setup", 0, "retire", "buffer allocation failed");
        const auto upload = rm.RequestBufferUpload(dst,
                                                   &data,
                                                   sizeof(data),
                                                   smvk::PipelineStageBit_Compute,
                                                   smvk::AccessFlags::ShaderRead);
        if (!upload.accepted())
            Fail("setup", 0, "retire", "buffer upload rejected");
        other = {};
        // Host-visible memory submits immediately and has no pending recording.
        if (upload.status == smvk::UploadStatus::Recorded) {
            if (rm.PollUpload(upload.ticket) != smvk::UploadStatus::Recorded)
                Fail("batching", 0, "retire", "unrelated buffer drained a pending copy");
            dst = {};
            if (rm.PollUpload(upload.ticket) != smvk::UploadStatus::Completed)
                Fail("lifetime", 0, "retire", "destination retired with outstanding copy");
            g_checks += 2;
        }
        rm.WaitForUploads();
    }

    const auto randVerts = [&]() { return uint32_t(1 + rng() % kMaxVerts); };
    // 0 indices = index-free mesh (the no-index-allocation path).
    const auto randIdx = [&]() { return uint32_t(rng() % (kMaxIdx + 1)); };

    const auto fillUpload = [&](tour::MeshData& up, uint32_t vc, uint32_t ic) {
        up.vertices.resize(vc);
        up.indices.resize(ic);
        for (uint32_t v = 0; v < vc; ++v) {
            up.vertices[v].pos = glm::vec3(float(v), float(v) * 0.25f, 0.f);
            up.vertices[v].normal = glm::vec3(0.f, 1.f, 0.f);
        }
        for (uint32_t i = 0; i < ic; ++i)
            up.indices[i] = i % vc;
        up.aabbMin = glm::vec3(-1.f);
        up.aabbMax = glm::vec3(1.f);
    };

    // Reads the returned handle's surface rows into the model (the draw args
    // ARE the heap ranges: absolute baseVertex / firstIndex).
    const auto addMesh = [&](tour::WorldPageStaticMeshHandle h, uint32_t vc, uint32_t ic) {
        const tour::StaticMesh* mesh = cluster->staticMeshes.get(h);
        if (!mesh || mesh->geometry.surfaces.empty())
            Fail("upload shape", 0, "addMesh", "returned handle has no surface");
        const tour::Surface& s = mesh->geometry.surfaces[0];
        MeshEntry e{h, {uint64_t(s.baseVertex), vc, 0}, {}};
        if (ic)
            e.index = {
                uint64_t(s.firstIndex) * sizeof(uint32_t), uint64_t(ic) * sizeof(uint32_t), 0};
        m.entries.push_back(e);
    };

    // The DeferDestroy margin rule (see the file header): a destroy at the
    // current published point keys its retirement at
    // published + smvk::limits::MaxFramesInFlight.
    const auto retireKey = [&]() { return m.published + smvk::limits::MaxFramesInFlight; };

    // Destroy a live mesh: the model rows move to retiring keyed at the
    // margin rule.
    const auto destroyEntry = [&](size_t slot) {
        const MeshEntry e = m.entries[slot];
        m.entries.erase(m.entries.begin() + slot);
        cluster->DestroyMesh(e.handle);
        m.vertexRetiring.push_back({e.vertex.base, e.vertex.size, retireKey()});
        if (e.index.size)
            m.indexRetiring.push_back({e.index.base, e.index.size, retireKey()});
    };

    for (uint32_t iter = 0; iter < iters; ++iter) {
        const char* op = "advance";
        if (iter % 25 == 0)
            std::printf("[fuzz] iter %u/%u (pub %llu sig %llu proc %llu, live %zu)\n",
                        iter,
                        iters,
                        (unsigned long long)m.published,
                        (unsigned long long)m.signaled,
                        (unsigned long long)m.processed,
                        m.entries.size());

        // ---- advance step (the fake swapchain rhythm) ----
        // "submitted" and "completed" are FOLDED: the streamer's dedicated-
        // queue transfer submits WAIT the last published graphics point
        // (UploadStreamer::submitTransfer), so a lagging host-side completion
        // signal would deadlock the single-threaded fuzz host inside
        // DeferDestroy's waitAll (the real swapchain's completions are
        // GPU-signaled, never host-blocked like that). Signaling eagerly at
        // publish keeps every waiter satisfied; the RETIREMENT cadence
        // still lags by construction - a destroy keys at
        // published + smvk::limits::MaxFramesInFlight, so it drains only after two MORE
        // publishes pass + a drain runs.
        {
            const uint64_t roll = rng() % 100;
            if (roll < 65) {
                // "frame round trip": 1-2 frames submit + complete.
                const uint32_t frames = uint32_t(1 + rng() % 2);
                for (uint32_t f = 0; f < frames; ++f) {
                    ++m.published;
                    vctx->NotifyGraphicsSubmit(gpuTimeline, m.published);
                    VkSemaphoreSignalInfo si{
                        VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, gpuTimeline, m.published};
                    if (vkSignalSemaphore(dev, &si) != VK_SUCCESS)
                        Fail("setup", iter, op, "timeline signal failed (non-monotonic?)");
                    m.signaled = m.published;
                }
                op = "publish";
            } else if (m.signaled > m.processed) {
                // Between-frames drain: everything keyed <= the signaled
                // counter is complete and retires now.
                vctx->ProcessDeferrredTasks();
                m.processed = m.signaled;
                m.PruneDrained();
                op = "process";
            }
        }

        // ---- main op ----
        const uint64_t kind = rng() % 100;
        if (kind < 26) {
            // Single upload (sometimes degenerate: 0 vertices -> clean {}).
            op = "uploadSingle";
            const bool degenerate = (rng() % 10) == 0;
            tour::MeshData up;
            if (!degenerate)
                fillUpload(up, randVerts(), randIdx());
            const auto h = cluster->UploadMesh(up);
            if (degenerate != h.empty()) {
                char d[96];
                std::snprintf(d,
                              sizeof d,
                              "degenerate=%d but handle %s",
                              int(degenerate),
                              h.empty() ? "empty" : "non-empty");
                Fail("uploadSingle result", iter, op, d);
            }
            if (!degenerate)
                addMesh(h, uint32_t(up.vertices.size()), uint32_t(up.indices.size()));
        } else if (kind < 36) {
            // Batch upload (sometimes with a degenerate entry mixed in: the
            // whole batch must fail with NOTHING held - the carve-loop
            // rollback frees every carved range).
            op = "uploadBatch";
            const size_t n = 1 + size_t(rng() % 6);
            const bool withDegenerate = n > 1 && (rng() % 3) == 0;
            std::vector<tour::MeshData> ups(n);
            for (size_t i = 0; i < n; ++i) {
                const bool deg = withDegenerate && i == n / 2;
                if (!deg)
                    fillUpload(ups[i], randVerts(), randIdx());
            }
            const auto hs = cluster->UploadMeshes(ups);
            if (withDegenerate) {
                if (!hs.empty())
                    Fail("uploadBatch all-or-nothing",
                         iter,
                         op,
                         "degenerate batch returned handles");
            } else {
                if (hs.size() != n)
                    Fail("uploadBatch all-or-nothing",
                         iter,
                         op,
                         "clean batch returned a short handle list");
                for (size_t i = 0; i < n; ++i)
                    addMesh(
                        hs[i], uint32_t(ups[i].vertices.size()), uint32_t(ups[i].indices.size()));
            }
        } else if (kind < 46) {
            // Direct batch (same degenerate coverage; sources address the
            // content blob with in-bounds offsets).
            op = "uploadDirect";
            const size_t n = 1 + size_t(rng() % 4);
            const bool withDegenerate = n > 1 && (rng() % 3) == 0;
            std::vector<smvk::StaticGeometrySource> srcs(n);
            for (size_t i = 0; i < n; ++i) {
                smvk::StaticGeometrySource& s = srcs[i];
                if (withDegenerate && i == n / 2) {
                    s.vertexCount = 0; // degenerate entry
                    continue;
                }
                s.vertexCount = randVerts();
                s.indexCount = randIdx();
                s.posSrc = rng() % (blob.size() -
                                    size_t(s.vertexCount) * sizeof(tour::PackedVertexPosition));
                s.shadeSrc = rng() % (blob.size() -
                                      size_t(s.vertexCount) * sizeof(tour::PackedVertexShading));
                s.idxSrc = rng() % (blob.size() - size_t(s.indexCount) * sizeof(uint32_t));
                s.aabbMin = glm::vec3(-1.f);
                s.aabbMax = glm::vec3(1.f);
            }
            const auto hs = cluster->UploadStaticMeshesDirect(blob.data(), srcs);
            // Zero-vertex sources are TOLERATED (an importer that dropped
            // every face yields an empty mesh that draws nothing), NOT a
            // batch failure — the batch path's all-or-nothing rollback is
            // for heap-exhaustion, not for empty primitives (see the
            // degenerate handling in geometry_upload.cpp, 4aed2052).
            if (hs.size() != n)
                Fail("uploadDirect batch size", iter, op, "batch returned a short handle list");
            for (size_t i = 0; i < n; ++i) {
                if (srcs[i].vertexCount == 0)
                    continue; // degenerate empty mesh: valid handle, no surface
                addMesh(hs[i], srcs[i].vertexCount, srcs[i].indexCount);
            }
        } else if (kind < 72 && !m.entries.empty()) {
            op = "destroyMesh";
            destroyEntry(size_t(rng() % m.entries.size()));
        } else if (kind < 82) {
            op = "texCreate";
            smvk::ImageCreateInfo ci{};
            ci.type = smvk::ImageType::Image2D;
            ci.extent = {1, 1, 1};
            ci.format = smvk::Format::RGBA8_UNorm;
            ci.usage = smvk::ImageUsage::Sampled;
            ci.name = "fuzz texture";
            // Cubes share the descriptor pool, but can never back a masked
            // material. Exercise allocation and retirement of both kinds.
            ci.isCubemap = (iter & 1u) != 0;
            ci.arrayLayers = ci.isCubemap ? 6u : 1u;
            const auto before = rm.NonCubeTextureBindingRevision();
            const auto allBefore = rm.TextureBindingRevision();
            const auto rayBefore = rm.RayTracingTextureRevision();
            auto holder = rm.CreateTexture(ci, nullptr);
            if (holder.empty())
                Fail("texCreate", iter, op, "texture creation failed");
            if (rm.TextureBindingRevision() == allBefore ||
                rm.RayTracingTextureRevision() != rayBefore ||
                (rm.NonCubeTextureBindingRevision() == before) != ci.isCubemap)
                Fail("texCreate", iter, op, "incorrect texture binding revision");
            const uint32_t slot = rm.GetTextureBindlessIndex(holder);
            CheckNewSlot(slot, iter, op);
            m.texSlotsLive.push_back(slot);
            m.textures.push_back(std::move(holder));
        } else if (kind < 90 && !m.textures.empty()) {
            // Holder release: the bindless slot must stay held until the
            // destroy's margin key drains.
            op = "texDestroy";
            const size_t slot = size_t(rng() % m.textures.size());
            const uint32_t bindlessSlot = m.texSlotsLive[slot];
            const bool cube = rm.IsCubemapTexture(m.textures[slot]);
            const auto before = rm.NonCubeTextureBindingRevision();
            const auto allBefore = rm.TextureBindingRevision();
            const auto rayBefore = rm.RayTracingTextureRevision();
            m.textures.erase(m.textures.begin() + slot);
            if (rm.TextureBindingRevision() == allBefore ||
                rm.RayTracingTextureRevision() != rayBefore ||
                (rm.NonCubeTextureBindingRevision() == before) != cube)
                Fail("texDestroy", iter, op, "incorrect texture binding revision");
            m.texSlotsLive.erase(m.texSlotsLive.begin() + slot);
            m.texSlotsRetiring.push_back({bindlessSlot, 1, retireKey()});
        } else if (kind < 92) {
            op = "flushUploads";
            vctx->FlushUploads();
            vctx->WaitForUploads();
        } else if (!m.entries.empty()) {
            // Shaping fallback: extra destroy when no other op applied.
            op = "destroyMesh*";
            destroyEntry(size_t(rng() % m.entries.size()));
        } else {
            op = "uploadSingle*";
            tour::MeshData up;
            fillUpload(up, randVerts(), randIdx());
            addMesh(
                cluster->UploadMesh(up), uint32_t(up.vertices.size()), uint32_t(up.indices.size()));
        }

        CheckBlocks(iter, op);
    }

    // ---- final drain: everything must return to the pool ----
    const char* op = "finalDrain";
    while (!m.entries.empty())
        destroyEntry(0);
    m.textures.clear(); // Holder dtors -> the deferred bindless retire chain
    for (uint32_t s : m.texSlotsLive)
        m.texSlotsRetiring.push_back({s, 1, retireKey()});
    m.texSlotsLive.clear();

    // Complete the timeline past every margin key + drain: nothing may
    // remain (the last destroy keyed at published + smvk::limits::MaxFramesInFlight).
    {
        VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                 nullptr,
                                 gpuTimeline,
                                 m.published + smvk::limits::MaxFramesInFlight};
        if (vkSignalSemaphore(dev, &si) != VK_SUCCESS)
            Fail("finalDrain", iters, op, "final signal failed");
        m.signaled = m.published + smvk::limits::MaxFramesInFlight;
        vctx->ProcessDeferrredTasks();
        m.processed = m.signaled;
        m.PruneDrained();
    }
    CheckBlocks(iters, op);

    smvk::StaticHeapArena::Statistics vs{}, is{};
    vs = smvk::staticVertexFmtHeap.m_staticVertexBlock.Stats();
    is = smvk::staticVertexFmtHeap.m_staticIndexBlock.Stats();
    if (vs.allocationCount != 0 || vs.allocationBytes != 0 || is.allocationCount != 0 ||
        is.allocationBytes != 0) {
        char d[160];
        std::snprintf(d,
                      sizeof d,
                      "vertex %llu/%llu, index %llu/%llu remain after full drain",
                      static_cast<unsigned long long>(vs.allocationCount),
                      (unsigned long long)vs.allocationBytes,
                      static_cast<unsigned long long>(is.allocationCount),
                      (unsigned long long)is.allocationBytes);
        Fail("full reclaim", iters, op, d);
    }
    ++g_checks; // full-reclaim check

    // A host signal does not complete queue submissions that waited on
    // this semaphore. Drain the last uploads and detach the fake timeline
    // before tearing down the renderer's remaining resources.
    vctx->FlushUploads();
    vctx->WaitForUploads();
    if (vkDeviceWaitIdle(dev) != VK_SUCCESS)
        Fail("finalDrain", iters, op, "device wait failed");
    vctx->NotifyGraphicsSubmit(VK_NULL_HANDLE, 0);
    vkDestroySemaphore(dev, gpuTimeline, nullptr);

    std::printf("[fuzz] checks=%d failures=0\n", g_checks);
    std::printf(
        "PASS retirement_fuzz (seed %llu, %u iterations)\n", (unsigned long long)g_seed, iters);
    // rm dies on scope exit (before window: the core's surface teardown
    // needs the live window), then the window + SDL.
    return 0;
}
