// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Canonical, per-source raster ownership contract. The source identity is the
// cluster registration + local node slot + generation; drawItems order and
// merged World node indexes are deliberately not identities.
//
// This CPU-only table is a safety boundary for the incremental cutover. The
// caller supplies persistent storage (AppArena) and publishes a complete,
// immutable snapshot after topology/compatibility changes. No allocations,
// GPU work, or legacy draw submissions occur here. A GPU submission can only
// take ownership after ALL required GPU resources and pass variants are ready.
#include <Engine/Renderer/gpu_scene_render_route.h>
#include <Engine/Renderer/gpu_scene_world.h>

#include <algorithm>
#include <cstdint>
#include <span>
#include <tuple>

namespace tour::gpu_scene {

// The shared GPU-scene lit fragment body already evaluates 2-4 layered
// materials using COLOR0 as blend weights. Its opaque depth/G-buffer paths
// are safe, but masked/transparent layering needs matching coverage in every
// depth, shadow and temporal consumer before it can own GPU raster draws.
// Keep this material-only gate separate from topology/residency admission.
[[nodiscard]] inline bool OpaqueLayeredRasterEligible(const tour::Material& material) noexcept {
    const int mode = material.values.layerMaterials.w;
    if (mode <= 1)
        return true; // ordinary material, including existing MASK/BLEND paths
    return mode <= 4 && material.alphaMode == tour::AlphaMode::Opaque &&
           material.shadingModel != tour::ShadingModel::Masked;
}

// GPU-scene work selection already chooses the finest registered resident
// LOD. Admit multi-LOD static meshes only when ALL cooked levels have known
// bounds: the instance/leaf sphere is their union, so frustum rejection
// remains conservative even if the selector falls back to a coarser LOD.
// Single-level meshes retain their historical fail-open bound behavior.
[[nodiscard]] inline bool RasterIndexedInstanceReady(const RenderDatabase& db,
                                                     Handle<Instance> id) noexcept {
    const Instance* instance = db.instances.Get(id);
    if (!instance)
        return false;
    const Mesh* mesh = db.meshes.Get({instance->refs.x, instance->refs.y});
    if (!mesh || mesh->lodCount == 0 || mesh->lodCount > 16 || mesh->firstLod >= db.lods.Size() ||
        mesh->lodCount > db.lods.Size() - mesh->firstLod ||
        (mesh->lodCount > 1 && !(mesh->flags & MeshFlagCompleteBounds)))
        return false;

    bool hasResidentGeometry = false;
    for (uint32_t level = 0; level < mesh->lodCount; ++level) {
        const auto& lod = db.lods.Rows()[mesh->firstLod + level];
        if (lod.identity.y != 1)
            return false;
        const bool resident = (mesh->residentMask & (1u << level)) != 0;
        if (resident != ((lod.value.flags & LodFlagResident) != 0))
            return false;
        if (mesh->lodCount > 1 && !(lod.value.flags & LodFlagBoundsKnown))
            return false;
        if (!resident)
            continue;
        // All-or-nothing: every surface of a resident LOD must be filterable
        // (a nonzero geometryId). A multi-surface LOD with one unresolvable
        // primitive must never be GPU-owned, or that primitive would vanish.
        if (!(lod.value.flags & LodFlagFilterable) || lod.value.submeshCount == 0u ||
            lod.value.submeshCount > kMaxSubmeshesPerLod ||
            lod.value.firstSubmesh >= db.submeshes.Size() ||
            lod.value.submeshCount > db.submeshes.Size() - lod.value.firstSubmesh)
            return false;
        for (uint32_t s = 0; s < lod.value.submeshCount; ++s) {
            const auto& submesh = db.submeshes.Rows()[lod.value.firstSubmesh + s];
            if (submesh.identity.y != 1 || submesh.value.geometryId == InvalidIndex)
                return false;
        }
        hasResidentGeometry = true;
    }
    return hasResidentGeometry;
}

enum class RasterOwner : uint8_t { Legacy, Gpu };

// Direct uses the per-material sorted renderer. Stream participates in the
// sorted merge and can use GPU buckets when every Blend is stream-compatible.
// Held is waiting for publication and must not read stale geometry.
enum class TransparentRoute : uint8_t { Direct, Stream, Held };

// Sorted transparency can combine adjacent back-culled and two-sided panes
// without sorting by material. The per-row flag preserves their different
// coverage rules in the shared lit shader.
struct SortedBlendRaster {
    smvk::RasterSettings raster;
    bool rejectBack;
};

[[nodiscard]] inline SortedBlendRaster ResolveSortedBlendRaster(smvk::RasterSettings raster,
                                                                bool mixedSides,
                                                                bool noCull) noexcept {
    const bool reject = !noCull && mixedSides && raster.cullMode == smvk::CullMode::Back;
    if (reject || noCull)
        raster.cullMode = smvk::CullMode::None;
    return {raster, reject};
}

[[nodiscard]] inline bool SameSortedBlendPipeline(const smvk::RasterSettings& a,
                                                  const smvk::BlendSettings& blendA,
                                                  const smvk::RasterSettings& b,
                                                  const smvk::BlendSettings& blendB) noexcept {
    // BlendSettings ordering excludes the color write mask.
    return !(a < b || b < a || blendA < blendB || blendB < blendA) &&
           blendA.blendState.attachment[0].colorWriteMask ==
               blendB.blendState.attachment[0].colorWriteMask;
}

struct RasterOwnershipEntry {
    SourceKey source{};
    // Compatibility is an admission *candidate*, never an ownership grant.
    bool staticOpaqueCompatible = false;
    RasterAlphaMode alphaMode = RasterAlphaMode::Opaque;
    TransparentRoute transparent = TransparentRoute::Direct;
};

class CanonicalRasterOwnership {
  public:
    // Sort caller-owned AppArena records once on topology or compatibility
    // revision changes. Duplicate/invalid source identities invalidate the
    // WHOLE publication: a partial ownership map cannot be used safely.
    [[nodiscard]] bool Publish(std::span<RasterOwnershipEntry> entries) {
        Reset();
        const auto less = [](const RasterOwnershipEntry& a, const RasterOwnershipEntry& b) {
            return std::tie(a.source.registration, a.source.slot, a.source.generation) <
                   std::tie(b.source.registration, b.source.slot, b.source.generation);
        };
        std::sort(entries.begin(), entries.end(), less);
        allBlendsAdmitted_ = true;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].source.registration || entries[i].source.slot == InvalidIndex ||
                (i && entries[i - 1].source == entries[i].source))
                return false;
            if (entries[i].alphaMode == RasterAlphaMode::Blend &&
                entries[i].transparent != TransparentRoute::Stream)
                allBlendsAdmitted_ = false;
        }
        entries_ = entries;
        valid_ = true;
        return true;
    }

    // Called at each flight boundary BEFORE raster preparation. If compute,
    // geometry publication or graphics setup fails, legacy retains every
    // source, including ones that were GPU-owned on an earlier flight.
    void BeginFrame() noexcept {
        gpuPrepared_ = false;
    }
    void CommitGpuPrepared() noexcept {
        gpuPrepared_ = valid_;
    }
    void Reset() noexcept {
        entries_ = {};
        valid_ = false;
        gpuPrepared_ = false;
    }

    [[nodiscard]] bool Valid() const noexcept {
        return valid_;
    }
    [[nodiscard]] bool GpuActive() const noexcept {
        return valid_ && gpuPrepared_;
    }
    [[nodiscard]] size_t Size() const noexcept {
        return entries_.size();
    }

    // Unknown/stale sources ALWAYS remain legacy-owned. This deliberately
    // fails closed when a dirty journal has not yet published a new identity.
    [[nodiscard]] RasterOwner Owner(SourceKey source) const noexcept {
        const auto* entry = FindActive(source);
        return entry && entry->staticOpaqueCompatible ? RasterOwner::Gpu : RasterOwner::Legacy;
    }
    [[nodiscard]] bool OwnsGpu(SourceKey source) const noexcept {
        return Owner(source) == RasterOwner::Gpu;
    }
    [[nodiscard]] bool OwnsLegacy(SourceKey source) const noexcept {
        return Owner(source) == RasterOwner::Legacy;
    }
    [[nodiscard]] RasterAlphaMode AlphaModeOf(SourceKey source) const noexcept {
        const auto* entry = FindActive(source);
        return entry ? entry->alphaMode : RasterAlphaMode::Opaque;
    }
    [[nodiscard]] TransparentRoute TransparentRouteOf(SourceKey source) const noexcept {
        const auto* entry = FindActive(source);
        return entry && entry->alphaMode == RasterAlphaMode::Blend ? entry->transparent
                                                                   : TransparentRoute::Direct;
    }
    // A single GPU bucket submission cannot interleave legacy draws in depth order.
    [[nodiscard]] bool CanBucketAllBlends() const noexcept {
        return GpuActive() && allBlendsAdmitted_;
    }
    // Build a per-flight GPU admission mask indexed by persistent instance
    // slots. A value is the CURRENT generation, or zero for legacy-owned
    // slots. Upload the whole mask before dispatch; the shader must compare
    // both slot and generation before emitting a visible verdict.
    // Compatibility is frozen at snapshot publication, while the caller
    // decides whether this frame actually commits GPU ownership.
    template <typename Finder>
    [[nodiscard]] bool BuildGenerationMask(std::span<uint32_t> mask, Finder&& find) const {
        std::fill(mask.begin(), mask.end(), 0u);
        if (!valid_)
            return false;
        for (const auto& entry : entries_) {
            if (!entry.staticOpaqueCompatible)
                continue;
            const Handle<Instance> id = find(entry.source);
            if (!id || id.slot >= mask.size() || mask[id.slot] != 0) {
                // A failed build must not leak a partly admitted mask
                // even if a future caller mistakenly uploads its storage.
                std::fill(mask.begin(), mask.end(), 0u);
                return false;
            }
            mask[id.slot] = id.generation;
        }
        return true;
    }

  private:
    [[nodiscard]] const RasterOwnershipEntry* FindActive(SourceKey source) const noexcept {
        if (!GpuActive() || !source.registration)
            return nullptr;
        const auto less = [](const RasterOwnershipEntry& a, const SourceKey& key) {
            return std::tie(a.source.registration, a.source.slot, a.source.generation) <
                   std::tie(key.registration, key.slot, key.generation);
        };
        const auto it = std::lower_bound(entries_.begin(), entries_.end(), source, less);
        return it != entries_.end() && it->source == source ? &*it : nullptr;
    }
    bool allBlendsAdmitted_ = false;
    std::span<const RasterOwnershipEntry> entries_{};
    bool valid_ = false;
    bool gpuPrepared_ = false;
};

} // namespace tour::gpu_scene
