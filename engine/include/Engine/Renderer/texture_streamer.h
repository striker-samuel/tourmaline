// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Texture streaming (Granite-lite): mip-tail residency with Skull & Bones
// style feedback-driven upgrades.
//
// The problem: every KTX2 texture uploads ALL mips into VRAM at load. A 4K
// BC7 texture is ~16 MiB resident even when it covers 20 pixels.
//
// The model: each streamed texture keeps its full mip chain conceptually,
// but only the contiguous tail [residentBase, fullMips) is backed by VRAM.
// The VkImage is allocated at the tail resolution (base extent >>
// residentBase) with (fullMips - residentBase) levels, so normalized-UV
// sampling just works at lower detail. Changing residency reallocates the
// image IN PLACE (same TextureHandle / ImageViewHandle / bindless slot),
// so baked MaterialValues indices never go stale.
//
// Feedback (what SHOULD be resident) is the minimum of two sources:
//   * GPU readback: the gfx filter reports the wanted mip per visible
//     meshlet's material texture slots (see Renderer/gfx_types; wired
//     through RequestMipFromLod).
//   * CPU heuristic: screen-coverage / distance demand (WantedMipFor*,
//     driven by the scene pass) covers pre-warming and edge cases.
// Both feed the same min-demand; Update() enforces the budget either way.
//
// Granite path: when sparse residency lands, only the RHI retarget changes
// (bind physical tiles instead of reallocating); this manager, the budget
// and the feedback inputs stay identical.
//
// Update runs between frames on the render thread. CPU decodes may finish
// later. Only this thread can publish a replacement and flush its uploads.

#include <Core/Memory/alloc_config.h>
#include <Engine/Memory/linear_vector.h>
#include <Engine/Memory/pool.h>
#include <Engine/smvk.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

struct ktxTexture2;

// (namespace/RHI boundary audit, todo 8.4) the texture streaming
// POLICY layer (budget, feedback, tail residency) is ENGINE-OWNED:
// tour:: is canonical, the RHI handle types it drives stay smvk::
// and are spelled QUALIFIED (the block is small enough to avoid the
// broad using-directive the bigger migration headers still carry).
// The smvk aliases at the bottom keep existing call sites compiling.

namespace smvk {
class ResourceManager; // the RHI upload context (fwd-decl: RHI-owned)
} // namespace smvk

namespace tour {

struct WorldPage;
struct TextureStreamRegistry;

// A stream of coarse requests still counts as activity, but it must not
// pin the sharpest mip visited since launch. Keep only the recent peak.
// Subtraction in uint32_t also handles wrap of the renderer frame index.
struct TextureMipDemand {
    uint32_t desiredBase = 0;
    uint32_t lastRequestFrame = 0;
    uint32_t lastSharpFrame = 0;
    bool everRequested = false;

    void Request(uint32_t mip, uint32_t frame, uint32_t cooldown) {
        if (!everRequested || mip <= desiredBase || frame - lastSharpFrame > cooldown) {
            desiredBase = mip;
            lastSharpFrame = frame;
        }
        everRequested = true;
        lastRequestFrame = frame;
    }

    void Decay(uint32_t frame, uint32_t cooldown, uint32_t floor) {
        if (!everRequested || frame - lastRequestFrame > cooldown)
            desiredBase = floor;
    }
};

struct TextureStreamerConfig {
    uint64_t budgetBytes = config::RuntimeConfig{}.TextureWorkingSet(); // logical mip budget
    uint32_t minResidentMips = 2; // floor: always keep >= N tail mips (tiny textures stay full)
    uint32_t initialResidentDimCap = 512; // initial upload: coarsest base with long side <= cap
    uint32_t maxUpgradesPerFrame = 2;     // realloc pacing (each costs a decode+transcode+upload)
    uint32_t maxDowngradesPerFrame = 8;
    uint32_t evictCooldownFrames = 30; // idle hysteresis before decaying to the floor
    float mipBias = 0.0f;              // added to wanted mip (negative = sharper)
    // Retarget transcode POLICY (a Basis-family payload re-decoded at a
    // demand upgrade/downgrade):
    //   false (default; the shipped App + cooked paks): REFUSE + swap in
    //     the solid-pink error texture (entry pinned). A Basis payload in
    //     a streaming pak violates the v4 cook contract (the cook
    //     pink-embeds failed transcodes, so GPU-ready paks never hit
    //     this) — the error is REPORTED and the pink surface is the
    //     visible "recook the pak" flag. Never a hitch, never a crash.
    //   true (the editor/authoring hosts): TRANSCODE in place (the same
    //     Basis->BC7 the first load runs — see PrepareKtxStreamPlan) and
    //     proceed with the REAL content. Authoring clusters stash SOURCE
    //     bytes by design (a foreign Basis .ktx2 rides the pool verbatim
    //     until the cook converts it), so refusing would pink every
    //     legitimately-sourced texture on its first demand upgrade —
    //     correctness over frame cost in the editor.
    bool allowRetargetTranscode = false;
    // Shared between upgrades, evictions and camera warmup. Zero pauses
    // retarget copies. Initial creation is part of the load, outside Update.
    uint64_t stagingBytesPerFrame = 12ull * 1024 * 1024;
    bool preferFullCutouts = false; // Bake RT opacity from sharp alpha at initial load.
};

struct TextureStreamingStats {
    uint64_t fullBytes = 0;     // what full-residency would cost
    uint64_t residentBytes = 0; // what is actually backed by VRAM
    uint32_t textureCount = 0;
    uint32_t fullResidentCount = 0; // textures currently at base 0
    uint32_t upgradesLastUpdate = 0;
    uint32_t downgradesLastUpdate = 0;
    uint64_t stagedBytes = 0; // includes unpublished replacement chunks
};

struct TextureStreamEntryDebug {
    uint32_t handleIndex = 0;
    uint32_t handleGen = 0;
    std::string name;
    uint32_t fullMips = 0;
    uint32_t residentBase = 0; // full-chain mip index backing image level 0
    uint32_t desiredBase = 0;  // feedback demand (min == sharpest)
    uint32_t residentWidth = 0;
    uint32_t residentHeight = 0;
    uint64_t residentBytes = 0;
    uint64_t fullBytes = 0;
    uint32_t lastRequestFrame = 0;
};

class TextureStreamer {
  public:
    explicit TextureStreamer(smvk::ResourceManager& ctx, TextureStreamerConfig config = {});
    ~TextureStreamer();

    TextureStreamer(const TextureStreamer&) = delete;
    TextureStreamer& operator=(const TextureStreamer&) = delete;

    // Pure tail-split (shared by StreamTexture and the pak cooker digest):
    // keep the coarsest minResidentMips mips resident at minimum, then walk
    // the base up while the resident-base extent still exceeds dimCap. The
    // cooker stamps tailFirstMip with these same numbers, so pass the
    // runtime config's values (defaults are the contract).
    static uint32_t InitialResidentBase(uint32_t fullMips,
                                        uint32_t baseLongSide,
                                        uint32_t minResidentMips,
                                        uint32_t dimCap);
    static uint32_t MaxResidentBase(uint32_t fullMips, uint32_t minResidentMips);
    // Per-texture byte caps for ordinary tails and opacity inputs. Small
    // cutouts return unused space to the remaining masks before admission.
    struct InitialCaps {
        uint64_t tail, opacity;
    };
    static InitialCaps InitialShares(uint64_t freeBytes,
                                     size_t count,
                                     std::vector<uint64_t> opacitySizes,
                                     uint64_t tailBytes = UINT64_MAX);
    // The existing tail stays resident. Charge only the missing levels.
    static uint32_t AffordableBase(uint32_t width,
                                   uint32_t height,
                                   uint32_t layers,
                                   uint32_t current,
                                   uint32_t wanted,
                                   uint64_t spare);

    // Logical bytes for each resident mip tail. KTX supercompression only
    // affects storage on disk. Native formats keep their decoded texel size.
    struct MipTails {
        // A 32-bit image extent has at most 32 levels plus the empty tail.
        std::array<uint64_t, 33> bytes{};
        static MipTails FromKtx(ktxTexture2& texture);
        uint32_t Fit(uint32_t current, uint32_t wanted, uint64_t spare) const;
    };

    // Decode + transcode + upload ONLY the initial tail of a KTX2 payload
    // and register it for streaming. The payload bytes must outlive the
    // registration (the glTF path keeps them in WorldPage::textureSources;
    // call ReleaseTextureSources() only after the streamer is done).
    // Returns an empty holder on failure (error already logged).
    smvk::Holder<smvk::TextureHandle> StreamTexture(const void* payload,
                                                    size_t payloadSize,
                                                    const std::string& debugName,
                                                    const smvk::ImageCreateInfo& imageCI = {});

    // Register an ALREADY-UPLOADED tail-resident texture for streaming
    // upgrades. Pass the loaded mip layout for native KTX textures. A
    // caller without metadata retains the BC7 estimate.
    // payloadData/payloadSize are the FULL embedded ktx bytes the
    // demand upgrades transcode from — same lifetime contract as
    // StreamTexture (pak path borrows the loaded pak image, pinned by the
    // cluster). residentBase is the full-chain mip backing image level 0.
    // Returns false when the handle is already registered.
    bool RegisterExisting(smvk::TextureHandle handle,
                          const void* payloadData,
                          size_t payloadSize,
                          const std::string& debugName,
                          uint32_t fullMips,
                          uint32_t baseWidth,
                          uint32_t baseHeight,
                          uint32_t arrayLayers,
                          uint32_t residentBase,
                          const MipTails* tails = nullptr,
                          bool opacityInput = false);

    // Associate the page on the loading thread before its first streamed upload.
    // The page can outlive the streamer or be dropped by a cancelled load.
    void TrackPage(WorldPage& page);

    // Drop a texture from the budget (call before destroying its holder).
    void Unregister(smvk::TextureHandle handle);

    // Feedback input: full-chain mip index the texture needs this frame
    // (0 = full res). Takes the minimum across callers; consumed by
    // Update(), which then decays it back toward the floor.
    void RequestMip(smvk::TextureHandle handle, uint32_t wantedFullMip, uint32_t frameIndex);

    // GPU-feedback input: RESIDENT-relative LOD as reported by the shader
    // (0 = sharpest resident mip). Converted to a full-chain mip with the
    // entry's residentBase (resident level r == full mip residentBase + r)
    // and fed to RequestMip. Out-of-range reports clamp to the tail.
    void RequestMipFromLod(smvk::TextureHandle handle, uint32_t residentLod, uint32_t frameIndex);

    // Pure conversion behind RequestMipFromLod (device-free, unit-tested).
    static uint32_t ResolveFullMip(uint32_t residentBase, uint32_t fullMips, uint32_t reportedLod);

    // Batch demand from the scene pass: bindless slot -> closest camera
    // distance (meters) among this frame's instances sampling it. Entries
    // are matched by their CURRENT bindless slot (stable across retargets);
    // slots absent from the map get no request and decay via Update().
    // Textures with no reporting instance keep their floor residency.
    void RequestMipsByDistance(const std::unordered_map<uint32_t, float>& minDistBySlot,
                               float viewportHeightPx,
                               float fovYRad,
                               uint32_t frameIndex,
                               float approxWorldSize = 2.0f);
    using FrameMinDistanceMap =
        std::unordered_map<uint32_t,
                           float,
                           std::hash<uint32_t>,
                           std::equal_to<uint32_t>,
                           tour::LinearAllocatorSTL<std::pair<const uint32_t, float>>>;
    void RequestMipsByDistance(const FrameMinDistanceMap& minDistBySlot,
                               float viewportHeightPx,
                               float fovYRad,
                               uint32_t frameIndex,
                               float approxWorldSize = 2.0f);

    // Bindless slot -> streamed TextureHandle snapshot for demand
    // consumers (slot-keyed GPU feedback). Slots without
    // a streamed texture hold an empty handle. Sized to the highest live
    // slot + 1 (may be shorter than the consume range; the consumer takes
    // the minimum).
    std::vector<smvk::TextureHandle> BuildBindlessSlotMap() const;

    // Per-slot meta for the gfx filter's draw-level demand publisher
    // (gfxfilter.hlsli PublishDrawDemand): baseLongSide + fullMips per
    // bindless slot, same sizing rule as BuildBindlessSlotMap. Slots
    // without a streamed texture report fullMips == 0 (the shader skips
    // them). Slots are stable across retargets, so this only changes on
    // register/unregister — gate uploads on SlotMetaEpoch.
    struct TextureSlotMeta {
        uint32_t longSide = 0; // max(baseWidth, baseHeight) texels
        uint32_t fullMips = 0; // 0 = slot holds no streamed texture
    };
    std::vector<TextureSlotMeta> BuildSlotMeta() const;
    void BuildSlotMeta(tour::FrameVector<TextureSlotMeta>& out) const;
    // Bumped on every register/unregister (NOT on retargets — the
    // slot->texture mapping is retarget-stable, only the slot set
    // changes). Consumers re-upload their meta table when this moves.
    uint64_t SlotMetaEpoch() const;

    // CPU heuristic: which full-chain mip satisfies `screenCoveragePx`
    // pixels of coverage for a texture with baseLongSide texels.
    // m = ceil(log2(base / coverage)) + bias, clamped to [0, fullMips).
    uint32_t WantedMipForScreenCoverage(uint32_t fullMips,
                                        uint32_t baseLongSide,
                                        float screenCoveragePx) const;
    static uint32_t WantedMipForScreenCoverage(uint32_t fullMips,
                                               uint32_t baseLongSide,
                                               float screenCoveragePx,
                                               float mipBias);

    // Distance-flavoured wrapper: coverage ~= viewportH * worldSize /
    // (2 * dist * tan(fovY/2)). worldSize is the approximate world-space
    // diameter the texture spans (default 2 m); per-texture bounds are a
    // future refinement, not a correctness issue (bias covers the error).
    uint32_t WantedMipForDistance(uint32_t fullMips,
                                  uint32_t baseLongSide,
                                  float distance,
                                  float viewportHeightPx,
                                  float fovYRad,
                                  float approxWorldSize = 2.0f) const;
    static uint32_t WantedMipForDistance(uint32_t fullMips,
                                         uint32_t baseLongSide,
                                         float distance,
                                         float viewportHeightPx,
                                         float fovYRad,
                                         float approxWorldSize,
                                         float mipBias);

    // Enforce the budget: upgrades toward demand, downgrades on pressure /
    // idle decay. Retarget failures are logged and skipped (never fatal).
    // Caller must FlushUploads() afterwards.
    // Returns the number of spare-budget prefetches published. Dropping
    // a handle from this frame's set immediately withdraws that hint.
    uint32_t Update(uint32_t frameIndex, std::span<const smvk::TextureHandle> prefetch = {});

    // Opportunistic work after Update. Never publishes an unfulfilled request
    // into normal demand, so a cut or cancellation cannot leak unbudgeted work.
    uint32_t WarmVisibleMips(const FrameMinDistanceMap& coveragePx,
                             uint32_t frameIndex,
                             uint64_t residentBytes,
                             std::chrono::steady_clock::time_point start,
                             float budgetMs);

    void SetConfig(const TextureStreamerConfig& config) {
        config_ = config;
    }
    const TextureStreamerConfig& GetConfig() const {
        return config_;
    }

    // O(1), nonblocking. Includes parked pages and room for demanded upgrades.
    bool PageCachePressure() const;
    // Called only on departure of a textured district.
    bool CoversPageImages(WorldPage& page) const;
    TextureStreamingStats GetStats() const;
    std::vector<TextureStreamEntryDebug> GetEntriesDebug() const;

    // BC7 block estimate for transcodes and legacy callers: 16 bytes per
    // 4x4 block per mip per layer, summed over [firstMip, firstMip+mipCount).
    static uint64_t EstimateResidentBytes(uint32_t baseWidth,
                                          uint32_t baseHeight,
                                          uint32_t firstMip,
                                          uint32_t mipCount,
                                          uint32_t arrayLayers = 1);

  private:
    struct Entry {
        smvk::TextureHandle handle{};
        const void* payloadData = nullptr; // non-owning (see StreamTexture)
        size_t payloadSize = 0;
        std::string name;
        uint32_t fullMips = 1;
        uint32_t baseWidth = 1;
        uint32_t baseHeight = 1;
        MipTails tails;
        uint32_t residentBase = 0;
        TextureMipDemand demand;
        uint32_t lastChangeFrame = 0;
        bool opacityInput = false;
        uint32_t allocationFailureFrame = 0;
        bool allocationBlocked = false;
        // Sticky error flag: this entry's payload was refused at a
        // retarget (a Basis-family payload in a streaming pak — the v4
        // cook contract violation) and its backing image was swapped to
        // the solid-pink error texture. Pinned entries never retarget
        // again (one pink swap per entry per run — the fix is recooking
        // the pak, not re-decoding the same broken payload).
        bool errorPinned = false;
    };

    static uint64_t EntryKey(smvk::TextureHandle h) {
        return (static_cast<uint64_t>(h.gen()) << 32) | h.index();
    }

    uint32_t initialBaseFor(uint32_t fullMips, uint32_t baseLongSide) const;
    uint32_t maxBaseFor(uint32_t fullMips) const; // coarsest base allowed by minResidentMips
    bool retarget(Entry& e, uint32_t newBase, uint32_t frameIndex);
    bool upgrade(Entry& e, uint32_t target, uint32_t frame, uint64_t& total);

    smvk::ResourceManager& ctx_;
    TextureStreamerConfig config_;
    friend struct TextureStreamRegistry;
    struct Decodes;
    std::shared_ptr<TextureStreamRegistry> registry_;
    uint32_t statsUpgrades_ = 0;
    uint32_t statsDowngrades_ = 0;
};

} // namespace tour
