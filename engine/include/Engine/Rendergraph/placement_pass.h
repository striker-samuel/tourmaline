// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Rendergraph PlacementPass: GPU tile-evaluation dispatch wiring.
//
// Owns per-tile-slot GPU buffers (instance array + atomic count) and the
// tile compute program, and shells the eval compute pass. The recording
// caller binds the program, pushes PlacementTilePush and dispatches —
// see PushAndDispatch. Barriers come from the pass buffer hints.
//
// Lifecycle (mirrors Particles):
//   PlacementPass pass;
//   pass.Ensure(ctx, rg, desc);          // resize-safe, once at load
//   pass.ClearTile(ctx, slot);           // zero the append counter
//   pass.BuildTilePush(layer, tile, ...) // CPU LayerBinding -> GPU push
//   auto& eval = pass.AddEvalPass(rg, slot);
//   eval.SetRecordingFunc([&](smvk::CommandBuffer& cmd){
//       pass.PushAndDispatch(cmd, push); });
//   // ...Execute... DownloadTile() for readback/parity/bake.
//
// Tile slots are persistent across frames (generation is on-demand, not
// per-frame); the rendergraph serializes eval passes via the RW hints.
// Slot <-> TileID assignment lives in PlacementSystem::TileCache (CPU);
// this struct only owns GPU memory + dispatch.

#include <Engine/Memory/pool.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Placement/placement_draw.h>
#include <Engine/Placement/placement_field_plan.h>
#include <Engine/Placement/placement_gpu.h>
#include <Engine/Placement/placement_mesh.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/Placement/placement_tile.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/gpu_scene_hierarchy.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/Utils/thread_pool.h>
#include <Engine/platform.h>
#include <atomic>
#include <bit>
#include <chrono>
#include <future>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace tour {

struct PlacementPassDesc {
    uint32_t maxInstancesPerTile = 65536; // per-slot append bound (capacity);
                                          // may be < the HLSL view bound
                                          // (65536) — the kernels guard with
                                          // the count buffer's capacity
    uint32_t maxTiles = 8;                // concurrent resident GPU tile slots
    const char* name = "placement";
    // Only batched canopy shares storage. The standalone and baked paths
    // retain separately addressable physical buffers for each slot.
    bool pageTiles = false;
};

struct PlacementPass {
    PlacementPassDesc desc{};
    uint32_t tileSlots = 0; // live slot count (== desc.maxTiles after Create)

    static constexpr uint32_t PageSlots = 32;
    uint32_t PageSize() const {
        return desc.pageTiles ? PageSlots : 1u;
    }
    size_t InstanceOffset(uint32_t s) const {
        return size_t(s % PageSize()) * desc.maxInstancesPerTile * sizeof(RenderInstance);
    }
    size_t CountOffset(uint32_t s) const {
        return size_t(s % PageSize()) * sizeof(PlacementCountGpu);
    }
    // Holders are page-indexed. Logical handles are repeated per slot so
    // scatter, constraints and draw all name the same backing resource.
    std::vector<smvk::Holder<smvk::BufferHandle>> instanceBuffers;
    std::vector<smvk::Holder<smvk::BufferHandle>> countBuffers;
    std::vector<smvk::LogicalBufferHandle> instanceLogicals;
    std::vector<smvk::LogicalBufferHandle> countLogicals;

    smvk::Holder<smvk::ShaderModuleHandle> tileModule;
    smvk::ShaderProgram tileProgram{};

    [[nodiscard]] bool Valid() const {
        const size_t pages = (tileSlots + PageSize() - 1) / PageSize();
        if (!tileSlots || instanceBuffers.size() != pages || countBuffers.size() != pages ||
            instanceLogicals.size() != tileSlots || countLogicals.size() != tileSlots)
            return false;
        for (uint32_t i = 0; i < tileSlots; i += PageSize()) {
            if (instanceBuffers[i / PageSize()].empty() || countBuffers[i / PageSize()].empty() ||
                instanceLogicals[i].empty() || countLogicals[i].empty())
                return false;
        }
        return true;
    }
    [[nodiscard]] bool ShadersValid() const {
        return tileProgram.shaderCount != 0 && !tileModule.empty();
    }

    bool EnsureShaders(smvk::ResourceManager& ctx, const char* tileCsPath = kPlacementTileCsPath) {
        if (ShadersValid())
            return true;
        try {
            if (tileModule.empty())
                tileModule = ctx.CreateShaderModule(
                    readFile(tileCsPath ? tileCsPath : kPlacementTileCsPath), "placementTileCS");
        } catch (...) {
            return false;
        }
        if (tileModule.empty())
            return false;
        smvk::Shader cs{
            .module = tileModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        tileProgram = {.shaders = {cs}, .shaderCount = 1};
        return true;
    }

    void DestroyShaders() {
        tileProgram = smvk::ShaderProgram();
        tileModule = {};
    }

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // program, re-Ensure. Returns true when anything moved; the released
    // old handle rides `retired` for the caller's retirement pass.
    [[nodiscard]] bool ReloadShaders(smvk::ResourceManager& ctx,
                                     std::vector<smvk::ShaderModuleHandle>& retired) {
        if (!SwapShaderModule(ctx, kPlacementTileCsPath, "placementTileCS", tileModule, retired))
            return false;
        tileProgram = smvk::ShaderProgram();
        EnsureShaders(ctx);
        return true;
    }

    bool Create(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const PlacementPassDesc& d,
                const char* tileCsPath = kPlacementTileCsPath) {
        if (d.maxInstancesPerTile == 0 || d.maxTiles == 0)
            return false;
        if (d.maxInstancesPerTile > 65536)
            return false; // the HLSL view bound
        Destroy(rg);
        std::vector<smvk::Holder<smvk::BufferHandle>> inst;
        std::vector<smvk::Holder<smvk::BufferHandle>> cnt;
        std::vector<smvk::LogicalBufferHandle> instL;
        std::vector<smvk::LogicalBufferHandle> cntL;
        const uint32_t page = d.pageTiles ? PageSlots : 1u;
        inst.reserve((d.maxTiles + page - 1) / page);
        cnt.reserve((d.maxTiles + page - 1) / page);
        instL.reserve(d.maxTiles);
        cntL.reserve(d.maxTiles);
        // These logical registrations outlive local GPU holders. Roll back
        // every successful registration on any partial allocation failure.
        auto rollback = [&] {
            for (size_t i = 0; i < instL.size(); i += page) {
                rg.FreeBuffer(instL[i]);
                rg.FreeBuffer(cntL[i]);
            }
        };
        for (uint32_t s = 0; s < d.maxTiles; s += page) {
            const uint32_t n = std::min(page, d.maxTiles - s);
            auto ib = ctx.CreateBuffer(sizeof(RenderInstance) * d.maxInstancesPerTile * n,
                                       smvk::BufferType_Storage,
                                       "placement tile instances");
            auto cb = ctx.CreateBuffer(
                sizeof(PlacementCountGpu) * n, smvk::BufferType_Storage, "placement tile count");
            if (ib.empty() || cb.empty()) {
                // Graceful by default (the RHI returns empty handles and
                // never decides policy); strict turns it into a loud abort
                // at the call site (see AGENTS.md — the error contract).
                smvk::OnResourceExhaustion("placement tile buffers");
                rollback();
                return false;
            }
            smvk::LogicalBufferHandle il = rg.AddExternalBuffer(ib, "placement tile instances");
            smvk::LogicalBufferHandle cl = rg.AddExternalBuffer(cb, "placement tile count");
            if (il.empty() || cl.empty()) {
                rg.FreeBuffer(il);
                rg.FreeBuffer(cl);
                smvk::OnResourceExhaustion("placement tile logicals");
                rollback();
                return false;
            }
            inst.push_back(std::move(ib));
            cnt.push_back(std::move(cb));
            instL.insert(instL.end(), n, il);
            cntL.insert(cntL.end(), n, cl);
        }
        desc = d;
        tileSlots = d.maxTiles;
        instanceBuffers = std::move(inst);
        countBuffers = std::move(cnt);
        instanceLogicals = std::move(instL);
        countLogicals = std::move(cntL);
        // Prime every append counter BEFORE first use: count/overflow zeroed
        // AND capacity published (DEVICE_LOCAL pages recycle garbage on
        // churn — the UploadDataToBuffer zero-on-creation convention; the
        // kernels' capacity guard reads it back).
        for (uint32_t s = 0; s < tileSlots; ++s)
            ClearTile(ctx, s);
        if (!EnsureShaders(ctx, tileCsPath)) {
            Destroy(rg);
            return false;
        }
        return true;
    }

    void Destroy(smvk::RenderGraph& rg) {
        for (uint32_t i = 0; i < tileSlots; i += PageSize()) {
            if (!instanceLogicals[i].empty())
                rg.FreeBuffer(instanceLogicals[i]);
            if (!countLogicals[i].empty())
                rg.FreeBuffer(countLogicals[i]);
        }
        instanceBuffers.clear();
        countBuffers.clear();
        instanceLogicals.clear();
        countLogicals.clear();
        tileSlots = 0;
    }

    bool Ensure(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const PlacementPassDesc& d,
                const char* tileCsPath = kPlacementTileCsPath) {
        const bool shapeOk = Valid() && desc.pageTiles == d.pageTiles &&
                             desc.maxInstancesPerTile == d.maxInstancesPerTile &&
                             desc.maxTiles == d.maxTiles && tileSlots == d.maxTiles;
        if (shapeOk) {
            desc = d;
            return EnsureShaders(ctx, tileCsPath);
        }
        return Create(ctx, rg, d, tileCsPath);
    }

    // Primes a slot's append counter for the next dispatch: count/overflow
    // zeroed AND capacity published (the kernels' guard reads it). Call
    // before recording the eval pass for that slot (uploads flush
    // immediately; the pass RW hint orders the dispatch after prior uses).
    void ClearTile(smvk::ResourceManager& ctx, uint32_t slot) const {
        assert(slot < tileSlots);
        PlacementCountGpu state{};
        state.capacity = desc.maxInstancesPerTile;
        ctx.UploadDataToBuffer(countBuffers[slot / PageSize()],
                               &state,
                               sizeof(state),
                               smvk::PipelineStageBit_Transfer,
                               smvk::AccessFlags::TransferWrite,
                               0,
                               CountOffset(slot));
    }

    uint64_t TileInstancesAddress(smvk::ResourceManager& ctx, uint32_t slot) const {
        assert(slot < tileSlots);
        return ctx.GetBufferDeviceAddress(instanceBuffers[slot / PageSize()]) +
               InstanceOffset(slot);
    }
    uint64_t TileCountAddress(smvk::ResourceManager& ctx, uint32_t slot) const {
        assert(slot < tileSlots);
        return ctx.GetBufferDeviceAddress(countBuffers[slot / PageSize()]) + CountOffset(slot);
    }

    // Eval compute pass shell for one tile slot. Caller binds tileProgram,
    // pushes PlacementTilePush (see BuildTilePush) and dispatches
    // PlacementDispatchGroups(candidateCount). Barriers: both slot buffers
    // are compute RW (append counter + instance writes).
    smvk::RenderPass& AddEvalPass(smvk::RenderGraph& rg,
                                  uint32_t slot,
                                  const char* name = "PlacementEval") const {
        assert(Valid() && slot < tileSlots);
        smvk::RenderPass& pass = rg.AddComputePass(name);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        pass.AddBufferHint(instanceLogicals[slot], rw);
        pass.AddBufferHint(countLogicals[slot], rw);
        return pass;
    }

    // Recording helper: bind + push + dispatch. No-op when empty.
    // Dispatch-setup contract (Phase 0): candidateCount sane, output BDAs
    // valid, prototype count within the kernels' 8 slots — asserted so a
    // mis-built push faults at dispatch setup, not as device garbage.
    // Non-const: CommandBuffer::BindComputePipeline takes smvk::ShaderProgram&.
    void PushAndDispatch(smvk::CommandBuffer& cmd, const PlacementTilePush& push) {
        assert(ShadersValid());
        if (push.candidateCount == 0)
            return;
        assert(push.outInstances != 0 && "placement: null instances BDA");
        assert(push.outCount != 0 && "placement: null count BDA");
        assert(push.protoCount >= 1 && push.protoCount <= 8 &&
               "placement: protoCount outside the kernel's 8 slots");
        cmd.BindComputePipeline(tileProgram);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch(PlacementDispatchGroups(push.candidateCount), 1, 1);
    }

    // Debug readback: count + instances for one slot (staging copy + fence
    // wait; stalls — parity checks, transient draws, bake only).
    // Returns the CLAMPED instance count (min of the raw count, the slot's
    // capacity and maxInstances), or UINT32_MAX on failure. overflowOut,
    // when non-null, receives the guard's dropped-accepted count — a
    // successful tile reports 0; > 0 means the capacity was too small and
    // the caller must treat the tile as an error/diagnostic, not a
    // truncated success.
    uint32_t DownloadTile(smvk::ResourceManager& ctx,
                          uint32_t slot,
                          std::vector<RenderInstance>& out,
                          uint32_t maxInstances,
                          uint32_t* overflowOut = nullptr) const {
        assert(slot < tileSlots);
        out.clear();
        PlacementCountGpu state;
        if (!ctx.DownloadDataFromBuffer(
                countBuffers[slot / PageSize()], &state, sizeof(state), CountOffset(slot)))
            return UINT32_MAX;
        if (overflowOut)
            *overflowOut = state.overflow;
        if (state.overflow > 0)
            std::fprintf(stderr,
                         "[Placement] tile slot %u OVERFLOW: %u accepted "
                         "candidates dropped (capacity %u) — raise "
                         "PlacementPassDesc::maxInstancesPerTile\n",
                         slot,
                         state.overflow,
                         state.capacity);
        uint32_t count = state.count;
        if (count > state.capacity)
            count = state.capacity; // raw -> clamped
        if (count > maxInstances)
            count = maxInstances;
        if (count == 0)
            return 0;
        out.resize(count);
        if (!ctx.DownloadDataFromBuffer(instanceBuffers[slot / PageSize()],
                                        out.data(),
                                        (size_t)count * sizeof(RenderInstance),
                                        InstanceOffset(slot)))
            return UINT32_MAX;
        return count;
    }

    // ---- CPU LayerBinding -> GPU push ----------------------------------
    // PR02: the density comes from the UPLOADED PROGRAM (instrBDA) —
    // there is no const-extraction and no 0.5 fallback. The caller
    // validates + uploads the program through PlacementProgramGpu and
    // passes its view; an invalid-for-GPU program refuses the fill
    // explicitly (the caller runs the CPU oracle instead — never a
    // silent approximation).
    static bool BuildTilePush(const PlacementSystem::LayerBinding& layer,
                              TileID tile,
                              const PlacementProgramView& program,
                              const PlacementEcoView& eco,
                              uint64_t instancesBDA,
                              uint64_t countBDA,
                              PlacementTilePush& out) {
        if (layer.domainKind != DomainKind::Grid || !layer.grid)
            return false;
        if (!program.Valid())
            return false;
        // The eco gate: a program that READS the painted layer refuses
        // when the LAYER carries no mask or the view is unresolved
        // (never a silent zero density).
        if (ProgramUsesEcotopeMask(layer.program) && (!layer.ecotope || !eco.Valid()))
            return false;
        out = PlacementTilePush{};
        out.outInstances = instancesBDA;
        out.outCount = countBDA;
        out.seedLo = (uint32_t)(layer.program.graphSeed & 0xFFFFFFFFull);
        out.seedHi = (uint32_t)(layer.program.graphSeed >> 32);
        out.nodeId = layer.program.nodeId;
        out.candidateCount = layer.config.candidatesPerTile;
        out.tileX = tile.x;
        out.tileY = tile.y;
        out.tileZ = tile.z;
        out.gridOrigin = layer.grid->origin;
        out.cellsX = layer.grid->cellsX;
        out.gridExtent = layer.grid->extent;
        out.cellsZ = layer.grid->cellsZ;
        out.densityScale = layer.config.densityScale;
        // noiseAmpRetired/noiseFreqRetired stay 0 (the program subsumes).
        out.minScale = layer.config.minScale;
        out.maxScale = layer.config.maxScale;
        out.slopeToRock = layer.config.slopeToRock ? 1u : 0u;
        out.slopeThresholdDeg = layer.config.slopeThresholdDeg;
        // Weighted prototype shares, clamped to the kernel's 8 slots.
        const size_t n = layer.prototypes.size() > 8 ? 8 : layer.prototypes.size();
        out.protoCount = (uint32_t)n;
        float* w[8] = {&out.weightsA.x,
                       &out.weightsA.y,
                       &out.weightsA.z,
                       &out.weightsA.w,
                       &out.weightsB.x,
                       &out.weightsB.y,
                       &out.weightsB.z,
                       &out.weightsB.w};
        for (size_t i = 0; i < n; ++i)
            *w[i] = layer.prototypes.at(i).weight;
        if (n == 0) {
            out.protoCount = 1;
            out.weightsA.x = 1.0f;
        }
        // The program tail (the graph SSA the kernel evaluates).
        out.instrBDA = program.instrBDA;
        out.instrCount = program.instrCount;
        out.acceptIndex = program.acceptIndex;
        // The ecotope-mask tail (PR04: the painted layer).
        out.ecoBDA = eco.bda;
        out.ecoW = eco.w;
        out.ecoH = eco.h;
        out.ecoChannels = eco.channels;
        out.ecoOX = eco.ox;
        out.ecoOZ = eco.oz;
        out.ecoSX = eco.sx;
        out.ecoSZ = eco.sz;
        return true;
    }
}; // struct PlacementPass

// ---------------------------------------------------------------------------
// The uploaded field program (PR02): converts FieldInstr -> GpuFieldInstr
// (the stable device layout), validates, uploads ONCE per (programId,
// revision) — the caller holds one PlacementProgramGpu per layer and
// re-Ensures after a graph edit/reload, never per frame. The kernels
// evaluate the actual SSA; invalid programs refuse at validation (the
// caller falls back to the CPU oracle with a diagnostic — never a
// silent density substitution).
// ---------------------------------------------------------------------------
struct PlacementProgramGpu {
    uint64_t programId = 0;
    uint64_t revision = 0;
    smvk::Holder<smvk::BufferHandle> instrs; // GpuFieldInstr[instrCount]
    smvk::LogicalBufferHandle instrsL{};
    uint32_t instrCount = 0;
    uint32_t acceptIndex = 0;
    PlacementFieldPlan fieldPlan;

    // PlacementScatterPush::flags bits 0..4 belong to raster, spline, canopy,
    // crown writes and stand selection. Mirror placement_hf_fields.cs.hlsl.
    static constexpr uint32_t kDeferHeight = 1u << 5;
    static constexpr uint32_t kDeferNormal = 1u << 6;
    static constexpr uint32_t kDirectMask = 1u << 7;

    // Scatter push bits, separate from PlacementDomainParams::flags.
    // Called after the upload and before activation, never per candidate.
    uint32_t HeightfieldFlags(PlacementFieldMode mode,
                              const PlacementSystem::LayerBinding& layer,
                              bool canopy,
                              uint32_t capacity,
                              PlacementFieldBudget budget = {}) const {
        if (mode == PlacementFieldMode::Baseline || !Valid() || layer.spline ||
            layer.domainKind != DomainKind::Heightfield ||
            layer.config.candidatesPerTile > capacity || instrCount > budget.instructions ||
            layer.prototypes.size() > 8 || !fieldPlan.Fits(budget))
            return 0;
        // The canopy permutation keeps native placement math and the full
        // stand, crown, tint and root outputs. It only implements the joint
        // optimization on a single density plane. Check the resolved tile
        // here, including after a graph or mask-channel edit.
        if (canopy) {
            if (mode != PlacementFieldMode::Combined || instrCount != 1 || !fieldPlan.NeedsMask() ||
                fieldPlan.Steps()[0].op.params[0] != 0.f || !layer.ecotope ||
                layer.ecotope->channels != 1 || layer.prototypes.empty() ||
                layer.config.candidatesPerTile != CanopyConfig::Side * CanopyConfig::Side ||
                layer.config.minSpacing != 0.f)
                return 0;
            static_assert(CanopyConfig::Side == 192);
            return kDeferHeight | kDeferNormal | kDirectMask;
        }
        uint32_t flags = 0;
        if (mode == PlacementFieldMode::Schedule || mode == PlacementFieldMode::Combined) {
            if (!fieldPlan.NeedsHeight())
                flags |= kDeferHeight;
            if (!fieldPlan.NeedsNormal())
                flags |= kDeferNormal;
        }
        if ((mode == PlacementFieldMode::DirectMask || mode == PlacementFieldMode::Combined) &&
            instrCount == 1 && fieldPlan.NeedsMask() && layer.prototypes.size() == 1)
            flags |= kDirectMask;
        return flags;
    }

    [[nodiscard]] bool Valid() const {
        return !instrs.empty() && !instrsL.empty() && instrCount > 0;
    }
    void Destroy(smvk::RenderGraph& rg) {
        if (!instrsL.empty())
            rg.FreeBuffer(instrsL);
        instrsL = {};
        instrs = {};
        instrCount = acceptIndex = 0;
        fieldPlan = {};
    }
    // Validates + converts + uploads. Returns false (with a stderr
    // diagnostic) when the program is not GPU-evaluable — the caller
    // must NOT dispatch; run the CPU oracle instead. The eco gate: a
    // program using EcotopeMask refuses when the layer carries no mask
    // (or an out-of-range paint channel) — never a silent zero density.
    bool Upload(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const PlacementSystem::LayerBinding& layer,
                uint64_t rev) {
        return Upload(ctx,
                      rg,
                      layer.program,
                      layer.programId,
                      rev,
                      layer.ecotope ? layer.ecotope->channels : 0);
    }
    // The explicit-eco form (the WORLD RUNTIME's authority: the paint
    // comes from the world's S-tile channels (4), not the layer binding).
    bool Upload(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const PlacementProgram& prog,
                uint64_t programIdIn,
                uint64_t rev,
                uint32_t ecoChannels) {
        const char* err = nullptr;
        if (!ValidateProgramForGpu(prog, ecoChannels, err)) {
            std::fprintf(stderr,
                         "[Placement] program %llu NOT GPU-evaluable: %s"
                         " — the layer runs on the CPU oracle\n",
                         (unsigned long long)programIdIn,
                         err ? err : "?");
            Destroy(rg);
            programId = revision = 0;
            return false;
        }
        Destroy(rg);
        const size_t n = prog.instrs.size();
        std::vector<GpuFieldInstr> gpu(n);
        for (size_t i = 0; i < n; ++i) {
            const FieldInstr& in = prog.instrs[i];
            gpu[i].op = static_cast<uint32_t>(in.op);
            gpu[i].a = in.a;
            gpu[i].b = in.b;
            gpu[i].reserved = 0;
            for (int k = 0; k < 4; ++k)
                gpu[i].params[k] = in.params[k];
        }
        instrs = ctx.CreateBuffer(
            sizeof(GpuFieldInstr) * n, smvk::BufferType_Storage, "placement field program");
        if (instrs.empty()) {
            smvk::OnResourceExhaustion("placement program instrs buffer");
            return false;
        }
        instrsL = rg.AddExternalBuffer(instrs, "placement field program");
        if (instrsL.empty()) {
            smvk::OnResourceExhaustion("placement program instrs logical");
            return false;
        }
        ctx.UploadDataToBuffer(instrs,
                               gpu.data(),
                               sizeof(GpuFieldInstr) * n,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        programId = programIdIn;
        revision = rev;
        instrCount = (uint32_t)n;
        acceptIndex = prog.acceptIndex;
        // An unavailable schedule simply leaves the original interpreter active.
        fieldPlan.Compile(prog, ecoChannels);
        return true;
    }
    // Re-uploads only when the (programId, revision) key changed.
    bool Ensure(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const PlacementSystem::LayerBinding& layer,
                uint64_t rev) {
        if (Valid() && programId == layer.programId && revision == rev)
            return true;
        return Upload(ctx, rg, layer, rev);
    }
    PlacementProgramView View(smvk::ResourceManager& ctx) const {
        PlacementProgramView v;
        v.instrBDA = Valid() ? ctx.GetBufferDeviceAddress(instrs) : 0;
        v.instrCount = instrCount;
        v.acceptIndex = acceptIndex;
        return v;
    }
};

// ---------------------------------------------------------------------------
// PR04: the uploaded ecotope weight mask — the painted layer the
// EcotopeMask FieldOp reads. Uploaded ONCE per mask edit (the caller
// re-Ensures after a paint change), never per frame. Invalid programs
// (maskless layers using EcotopeMask) refuse at validation.
// ---------------------------------------------------------------------------
inline constexpr uint32_t kPlacementMaxEcoTexels = 1048576; // 4 MiB

struct PlacementEcoMaskGpu {
    smvk::Holder<smvk::BufferHandle> weights; // float[channels*h*w]
    smvk::LogicalBufferHandle weightsL{};
    uint32_t w = 0, h = 0, channels = 0;

    [[nodiscard]] bool Valid() const {
        return !weights.empty() && !weightsL.empty() && channels >= 1;
    }
    void Destroy(smvk::RenderGraph& rg) {
        if (!weightsL.empty())
            rg.FreeBuffer(weightsL);
        weightsL = {};
        weights = {};
        w = h = channels = 0;
    }
    bool Upload(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const EcotopeMaskData& eco,
                std::span<const uint32_t> stands = {}) {
        Destroy(rg);
        if (!eco.valid() || (!stands.empty() && stands.size() != 32 * 32))
            return false;
        if (eco.weights.size() + stands.size() > kPlacementMaxEcoTexels)
            return false;
        weights = ctx.CreateBuffer(sizeof(float) * eco.weights.size() + stands.size_bytes(),
                                   smvk::BufferType_Storage,
                                   "placement ecotope mask");
        if (weights.empty()) {
            smvk::OnResourceExhaustion("placement ecotope mask buffer");
            return false;
        }
        weightsL = rg.AddExternalBuffer(weights, "placement ecotope mask");
        if (weightsL.empty()) {
            smvk::OnResourceExhaustion("placement ecotope mask logical");
            return false;
        }
        ctx.UploadDataToBuffer(weights,
                               eco.weights.data(),
                               sizeof(float) * eco.weights.size(),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        if (!stands.empty())
            ctx.UploadDataToBuffer(weights,
                                   stands.data(),
                                   stands.size_bytes(),
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   sizeof(float) * eco.weights.size());
        w = eco.width;
        h = eco.height;
        channels = eco.channels;
        return true;
    }
    PlacementEcoView View(smvk::ResourceManager& ctx) const {
        PlacementEcoView v;
        v.bda = Valid() ? ctx.GetBufferDeviceAddress(weights) : 0;
        v.w = w;
        v.h = h;
        v.channels = channels;
        return v;
    }
    // The CPU-side view of the SAME data (origin/spacing from the source
    // mask — the caller fills them; the buffer carries only the grid).
    static PlacementEcoView ViewOf(const EcotopeMaskData& eco) {
        PlacementEcoView v;
        v.w = eco.width;
        v.h = eco.height;
        v.channels = eco.channels;
        v.ox = eco.origin.x;
        v.oz = eco.origin.y;
        v.sx = eco.spacing.x;
        v.sz = eco.spacing.y;
        return v;
    }
};

// ---------------------------------------------------------------------------
// PR05: GPU tile-slot residency — the TileKey -> PlacementPass slot map
// with generation tokens. The caller claims a slot when dispatching a
// tile's scatter chain, and publishes/retires with the rendergraph's
// in-flight conventions (never reassign a slot a prior frame's cull/
// draw still reads). A delayed publish against a stale generation (the
// slot was re-claimed under a newer activation) is refused — a rapid
// editor repaint can never read half-tenant contents.
// ---------------------------------------------------------------------------
struct PlacementGpuTileSlot {
    TileKey key{};           // empty programId = FREE
    uint64_t generation = 0; // the activation token (bumped per claim)
    uint64_t lastUse = 0;    // LRU stamp
    bool generating = false; // claimed, dispatched, not yet published
};

struct PlacementGpuTiles {
    std::vector<PlacementGpuTileSlot> slots;
    uint64_t tick_ = 0;

    void Init(uint32_t slotCount) {
        slots.assign(slotCount, PlacementGpuTileSlot{});
        tick_ = 0;
    }
    [[nodiscard]] bool Valid() const {
        return !slots.empty();
    }

    // The slot serving key, or -1 (bumps LRU). FREE slots never match:
    // a real key carries programId != 0.
    int32_t Find(const TileKey& key) {
        if (key.programId == 0)
            return -1;
        for (size_t i = 0; i < slots.size(); ++i)
            if (slots[i].key == key) {
                slots[i].lastUse = ++tick_;
                return int32_t(i);
            }
        return -1;
    }
    // Claims a slot for key: a FREE one first, else the LRU
    // non-generating (published) one — evicting means REASSIGNMENT (the
    // caller guarantees the prior tenant's frames retired). -1 when
    // every slot is mid-generation.
    int32_t Claim(const TileKey& key) {
        int32_t victim = -1;
        uint64_t best = ~0ull;
        for (size_t i = 0; i < slots.size(); ++i) {
            PlacementGpuTileSlot& s = slots[i];
            if (s.key.programId == 0) {
                assign(s, key);
                return int32_t(i);
            }
            if (!s.generating && s.lastUse < best) {
                best = s.lastUse;
                victim = int32_t(i);
            }
        }
        if (victim < 0)
            return -1;
        assign(slots[size_t(victim)], key);
        return victim;
    }
    // Publishes a claimed slot. Refuses when the slot was re-claimed
    // under a newer activation (stale generation) or the key moved.
    bool Finish(int32_t slot, const TileKey& key, uint64_t generation) {
        if (slot < 0 || slot >= int32_t(slots.size()))
            return false;
        PlacementGpuTileSlot& s = slots[size_t(slot)];
        if (!s.generating || s.generation != generation || !(s.key == key))
            return false;
        s.generating = false; // published: the tenant's buffers are readable
        s.lastUse = ++tick_;
        return true;
    }
    // Retires a published slot back to FREE (the caller guarantees the
    // in-flight cull/draw users retired).
    void Release(int32_t slot) {
        if (slot < 0 || slot >= int32_t(slots.size()))
            return;
        slots[size_t(slot)] = PlacementGpuTileSlot{};
    }
    // The LIVE (published) keys, for diagnostics/LRU walks.
    template <typename Func> void ForEachPublished(Func&& func) const {
        for (const PlacementGpuTileSlot& s : slots)
            if (s.key.programId != 0 && !s.generating)
                func(s);
    }

  private:
    void assign(PlacementGpuTileSlot& s, const TileKey& key) {
        s.key = key;
        s.generation = ++tick_;
        s.generating = true;
        s.lastUse = tick_;
    }
};

// ---------------------------------------------------------------------------
// The draw program pair (the placement instanced VS + the diagnostic
// unlit PS). The VS preserves the scene push's first 192B (its tail
// rides at kPlacementVsPushOffset), so the pipeline uses the SAME 256B
// scene layout every other draw uses and the material system's lit
// fragments bind unchanged. See placement_draw.h's recording contract.
// ---------------------------------------------------------------------------
struct PlacementDrawPrograms {
    static constexpr const char* kGbufferPs = "content/shaders/placement_gbuffer.frag.hlsl.spv";
    static constexpr const char* kSurfacePs = "content/shaders/placement_surface.frag.hlsl.spv";
    static constexpr const char* kPlanarPs =
        "content/shaders/placement_surface.frag.hlsl.planar.spv";
    static constexpr const char* kCutoutPs = "content/shaders/placement_cutout.frag.hlsl.spv";
    smvk::Holder<smvk::ShaderModuleHandle> cutoutModule;
    smvk::ShaderProgram cutoutDepth{};
    smvk::Holder<smvk::ShaderModuleHandle> planarModule;
    smvk::ShaderProgram planar{};
    bool planarMissing = false;
    static constexpr const char* kTaskPath = "content/shaders/placement_instanced.task.hlsl.spv";
    static constexpr const char* kMeshPath = "content/shaders/placement_instanced.mesh.hlsl.spv";
    static constexpr const char* kCardTaskPath = "content/shaders/placement_card.task.hlsl.spv";
    static constexpr const char* kCardMeshPath = "content/shaders/placement_card.mesh.hlsl.spv";
    struct MeshPair {
        smvk::Holder<smvk::ShaderModuleHandle> task, mesh;
        bool attempted = false;
        bool Ready() const {
            return !task.empty() && !mesh.empty();
        }
        bool Ensure(smvk::ResourceManager& ctx, const char* taskPath, const char* meshPath) {
            if (!attempted && smvk::CountedMeshIndirectLimit()) {
                attempted = true;
                try {
                    task = ctx.CreateShaderModule(readFile(taskPath), "placementAS");
                    mesh = ctx.CreateShaderModule(readFile(meshPath), "placementMS");
                    if (!Ready())
                        smvk::OnResourceExhaustion("placement task/mesh shaders");
                } catch (...) {
                    task = {};
                    mesh = {};
                }
                if (!Ready()) {
                    task = {};
                    mesh = {};
                }
            }
            return Ready();
        }
    };
    MeshPair solids, cards;
    bool EnsureMesh(smvk::ResourceManager& ctx) {
        return solids.Ensure(ctx, kTaskPath, kMeshPath);
    }
    bool EnsureCardMesh(smvk::ResourceManager& ctx) {
        return cards.Ensure(ctx, kCardTaskPath, kCardMeshPath);
    }

    smvk::Holder<smvk::ShaderModuleHandle> vsModule, psModule, gbufferModule;
    smvk::ShaderProgram program{};
    smvk::ShaderProgram depthOnly{};
    smvk::ShaderProgram gbuffer{};

    // Only the surface passes include CrownSelect. The same indexed
    // and mesh card programs both keep the full atlas selection.
    [[nodiscard]] smvk::Shader SolidFragment(smvk::Shader fragment) const {
        if (fragment.specialization || fragment.module.empty() ||
            fragment.stage != smvk::ShaderStage::Fragment || cutoutModule.empty() ||
            (fragment.module != smvk::ShaderModuleHandle(cutoutModule) &&
             fragment.module != smvk::ShaderModuleHandle(psModule) &&
             fragment.module != smvk::ShaderModuleHandle(planarModule) &&
             fragment.module != smvk::ShaderModuleHandle(gbufferModule)))
            return fragment;
        static const auto solid = [] {
            auto spec = std::make_shared<smvk::ShaderSpecialization>();
            spec->Set(35, 1u); // placementSolidMesh in placement_canopy.hlsli
            return spec;
        }();
        fragment.specialization = solid;
        return fragment;
    }

    // Opaque placements can also draw without a prepass. Each visible
    // fragment must occlude later geometry, even with single-sample depth.
    static constexpr smvk::DepthSettings OpaqueDepth() {
        return {.depthFunc = smvk::CompareOp::GreaterEqual,
                .writeEnable = true,
                .depthTestEnable = true};
    }

    // The mask and material draws must use the same commands and shader
    // inputs. A missing receiver or cutout program keeps the single pass.
    [[nodiscard]] bool SeparateCoverage(bool receivers, bool batchedCanopy) const {
        return receivers && batchedCanopy && cutoutDepth.shaderCount == 2 &&
               gbuffer.shaderCount == 2;
    }
    static constexpr smvk::DepthSettings PrepassedDepth() {
        return {.depthFunc = smvk::CompareOp::Equal, .writeEnable = false, .depthTestEnable = true};
    }

    [[nodiscard]] bool Valid() const {
        return program.shaderCount == 2 && !vsModule.empty() && !psModule.empty();
    }
    // Mirrors share the camera's vertex and mesh stages. The single color
    // attachment needs a matching fragment interface for both draw paths.
    bool EnsurePlanar(smvk::ResourceManager& ctx) {
        if (planar.shaderCount == 2)
            return true;
        if (planarMissing || !Valid() || cutoutModule.empty())
            return false;
        if (planarModule.empty()) {
            try {
                planarModule = ctx.CreateShaderModule(readFile(kPlanarPs), "placementPlanarPS");
            } catch (...) {
                planarModule = {};
            }
            if (planarModule.empty()) {
                // Retry on shader reload, never perform file I/O every frame.
                planarMissing = true;
                std::fprintf(
                    stderr, "[Placement] missing %s, skipping reflected layers\n", kPlanarPs);
                return false;
            }
        }
        planar = program;
        planar.shaders[1].module = planarModule;
        return true;
    }

    bool Ensure(smvk::ResourceManager& ctx,
                const char* vsPath = kPlacementInstancedVsPath,
                const char* psPath = kPlacementUnlitPsPath) {
        if (Valid())
            return true;
        try {
            if (vsModule.empty())
                vsModule = ctx.CreateShaderModule(
                    readFile(vsPath ? vsPath : kPlacementInstancedVsPath), "placementInstancedVS");
            if (cutoutModule.empty() && psPath && std::string_view(psPath) == kSurfacePs)
                cutoutModule = ctx.CreateShaderModule(readFile(kCutoutPs), "placementCutout");
            if (psModule.empty())
                psModule = ctx.CreateShaderModule(readFile(psPath ? psPath : kPlacementUnlitPsPath),
                                                  "placementUnlitPS");
        } catch (...) {
            return false;
        }
        if (vsModule.empty() || psModule.empty())
            return false;
        smvk::Shader vs{
            .module = vsModule, .entryPoint = "mainVS", .stage = smvk::ShaderStage::Vertex};
        smvk::Shader ps{
            .module = psModule, .entryPoint = "mainPS", .stage = smvk::ShaderStage::Fragment};
        program = {.shaders = {vs, ps}, .shaderCount = 2};
        // Same instance transforms in the camera and light views.
        depthOnly = {.shaders = {vs}, .shaderCount = 1};
        if (!cutoutModule.empty()) {
            smvk::Shader mask{.module = cutoutModule,
                              .entryPoint = "mainPS",
                              .stage = smvk::ShaderStage::Fragment};
            cutoutDepth = {.shaders = {vs, mask}, .shaderCount = 2};
        }
        // Camera placements must cover any terrain receiver behind them.
        // Keep depth-only available when the optional fragment is absent.
        if (gbufferModule.empty()) {
            try {
                gbufferModule = ctx.CreateShaderModule(readFile(kGbufferPs), "placementGbuffer");
            } catch (...) {
                return true;
            }
        }
        if (!gbufferModule.empty()) {
            smvk::Shader receiver{.module = gbufferModule,
                                  .entryPoint = "mainPS",
                                  .stage = smvk::ShaderStage::Fragment};
            gbuffer = {.shaders = {vs, receiver}, .shaderCount = 2};
        }
        return true;
    }
    void Destroy() {
        program = smvk::ShaderProgram();
        depthOnly = smvk::ShaderProgram();
        gbuffer = smvk::ShaderProgram();
        gbufferModule = {};
        cutoutDepth = smvk::ShaderProgram();
        cutoutModule = {};
        planar = smvk::ShaderProgram();
        planarModule = {};
        planarMissing = false;
        solids = {};
        cards = {};
        vsModule = {};
        psModule = {};
    }

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // program, re-Ensure. Returns true when anything moved; the released
    // old handles ride `retired` for the caller's retirement pass.
    [[nodiscard]] bool ReloadShaders(smvk::ResourceManager& ctx,
                                     std::vector<smvk::ShaderModuleHandle>& retired,
                                     const char* psPath = kPlacementUnlitPsPath) {
        bool any = false;
        any |= SwapShaderModule(
            ctx, kPlacementInstancedVsPath, "placementInstancedVS", vsModule, retired);
        any |= SwapShaderModule(ctx, psPath, "placementPS", psModule, retired);
        any |= SwapShaderModule(ctx, kGbufferPs, "placementGbuffer", gbufferModule, retired);
        if (solids.Ready()) {
            any |= SwapShaderModule(ctx, kTaskPath, "placementAS", solids.task, retired);
            any |= SwapShaderModule(ctx, kMeshPath, "placementMS", solids.mesh, retired);
        }
        if (cards.Ready()) {
            any |= SwapShaderModule(ctx, kCardTaskPath, "placementAS", cards.task, retired);
            any |= SwapShaderModule(ctx, kCardMeshPath, "placementMS", cards.mesh, retired);
        }
        if (!cutoutModule.empty())
            any |= SwapShaderModule(ctx, kCutoutPs, "placementCutout", cutoutModule, retired);
        planarMissing = false;
        if (!planarModule.empty())
            any |= SwapShaderModule(ctx, kPlanarPs, "placementPlanarPS", planarModule, retired);
        if (!any)
            return false;
        program = smvk::ShaderProgram();
        depthOnly = smvk::ShaderProgram();
        gbuffer = smvk::ShaderProgram();
        planar = smvk::ShaderProgram();
        if (Ensure(ctx, kPlacementInstancedVsPath, psPath) && !planarModule.empty())
            EnsurePlanar(ctx);
        return true;
    }
};

// ---------------------------------------------------------------------------
// PR03: the per-(tile slot, view) visible-path scratch. The persistent
// 40-byte instances NEVER move per camera frame — only the visible-
// index list does. One set per (slot, view); overlapping in-flight
// frames need their own sets (the rendergraph's logical/external
// buffer + in-flight retirement conventions apply).
//
// Frame cadence (per slot-view):
//   ClearFrame  — zero the mask + the bin slab (counts/appendNext;
//                 offsets/total are rewritten by prefix anyway)
//   cull -> prefix -> scatter -> drawbuild  (four compute passes; the
//                 rendergraph's buffer-hint edges order them)
//   SeedIndirect — once per prototype-table change, at the RUNTIME
//                 level: uploads the proto table (bounds + distance +
//                 index range) as a read-only BDA buffer; the cull and
//                 draw-build reads carry its address. The indirect
//                 buffer stays single-scope-written by drawbuild every
//                 frame.
// ---------------------------------------------------------------------------
struct PlacementVisibleSet {
    smvk::Holder<smvk::BufferHandle> mask;    // bitpack verdict: maxInstances/32 words
    smvk::Holder<smvk::BufferHandle> bins;    // PlacementBinsGpu
    smvk::Holder<smvk::BufferHandle> visible; // uint32[maxInstances]
    smvk::Holder<smvk::BufferHandle>
        indirect; // PlacementIndirectCmd[kPlacementMaxProtos] (smvk::BufferType_Indirect)
    smvk::LogicalBufferHandle maskL{}, binsL{}, visibleL{}, indirectL{};
    uint32_t maxInstances = 0;
    uint64_t diagnosticFrame = 0;

    [[nodiscard]] bool Valid() const {
        return !mask.empty() && !bins.empty() && !visible.empty() && !indirect.empty() &&
               !maskL.empty() && !binsL.empty() && !visibleL.empty() && !indirectL.empty();
    }
    void Destroy(smvk::RenderGraph& rg) {
        for (smvk::LogicalBufferHandle l : {maskL, binsL, visibleL, indirectL})
            if (!l.empty())
                rg.FreeBuffer(l);
        maskL = {};
        binsL = {};
        visibleL = {};
        indirectL = {};
        mask = {};
        bins = {};
        visible = {};
        indirect = {};
        maxInstances = 0;
        diagnosticFrame = 0;
    }
    bool Create(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                uint32_t maxInst,
                bool crossfade = false) {
        Destroy(rg);
        if (maxInst == 0 || maxInst > kPlacementMaxTileInstances)
            return false;
        mask = ctx.CreateBuffer(sizeof(uint32_t) * ((maxInst + 31) / 32),
                                smvk::BufferType_Storage,
                                "placement cull mask");
        bins = ctx.CreateBuffer(
            sizeof(PlacementBinsGpu), smvk::BufferType_Storage, "placement cull bins");
        visible = ctx.CreateBuffer(sizeof(uint32_t) * maxInst * (crossfade ? 2 : 1),
                                   smvk::BufferType_Storage,
                                   "placement visible");
        indirect = ctx.CreateBuffer(kPlacementIndirectStride * kPlacementMaxProtos,
                                    smvk::BufferType_Indirect,
                                    "placement indirect");
        if (mask.empty() || bins.empty() || visible.empty() || indirect.empty()) {
            smvk::OnResourceExhaustion("placement visible-set buffers");
            return false;
        }
        maskL = rg.AddExternalBuffer(mask, "placement cull mask");
        binsL = rg.AddExternalBuffer(bins, "placement cull bins");
        visibleL = rg.AddExternalBuffer(visible, "placement visible");
        indirectL = rg.AddExternalBuffer(indirect, "placement indirect");
        if (maskL.empty() || binsL.empty() || visibleL.empty() || indirectL.empty()) {
            smvk::OnResourceExhaustion("placement visible-set logicals");
            return false;
        }
        maxInstances = maxInst;
        // Creation-zero the atomics (the zero-on-creation convention).
        ClearFrame(ctx);
        return true;
    }
    // Per-frame zero of the mask + the bin slab's atomics.
    void ClearFrame(smvk::ResourceManager& ctx) const {
        assert(Valid());
        const std::vector<uint32_t> zeros((maxInstances + 31) / 32, 0);
        ctx.UploadDataToBuffer(mask,
                               zeros.data(),
                               sizeof(uint32_t) * zeros.size(),
                               smvk::PipelineStageBit_Transfer,
                               smvk::AccessFlags::TransferWrite,
                               0,
                               0);
        PlacementBinsGpu zeroBins{};
        ctx.UploadDataToBuffer(bins,
                               &zeroBins,
                               sizeof(zeroBins),
                               smvk::PipelineStageBit_Transfer,
                               smvk::AccessFlags::TransferWrite,
                               0,
                               0);
    }
    // NOTE: no indirect seeding here. The draw-build kernel owns the
    // COMPLETE command (the immutable halves read from the proto-table
    // BDA that SeedIndirect uploaded); the indirect buffer is
    // single-scope-written (COMPUTE) per frame. The old
    // SeedIndirect-uploaded immutable halves were the
    // stranded-upload-write hazard (todo.txt): an UPLOAD's bytes on a
    // buffer this set's kernel rewrites in the same frame never became
    // visible to the indirect draw.
    uint64_t MaskAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(mask);
    }
    uint64_t BinsAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(bins);
    }
    uint64_t VisibleAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(visible);
    }
    uint64_t IndirectAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(indirect);
    }
    // The indirect buffer HANDLE (the renderer's DrawIndexedIndirect).
    smvk::BufferHandle IndirectBuffer() const {
        return indirect;
    }
};

// The chain's shader program set (cull + prefix + scatter + drawbuild).
struct PlacementCullPrograms {
    smvk::Holder<smvk::ShaderModuleHandle> cullModule, prefixModule, scatterModule, buildModule;
    smvk::ShaderProgram cullProgram{}, prefixProgram{}, scatterProgram{}, buildProgram{};

    [[nodiscard]] bool Valid() const {
        return cullProgram.shaderCount != 0 && prefixProgram.shaderCount != 0 &&
               scatterProgram.shaderCount != 0 && buildProgram.shaderCount != 0 &&
               !cullModule.empty() && !prefixModule.empty() && !scatterModule.empty() &&
               !buildModule.empty();
    }
    bool Ensure(smvk::ResourceManager& ctx,
                const char* cullCsPath = kPlacementCullCsPath,
                const char* prefixCsPath = kPlacementPrefixCsPath,
                const char* scatterCsPath = kPlacementScatterVisCsPath,
                const char* buildCsPath = kPlacementDrawBuildCsPath) {
        if (Valid())
            return true;
        try {
            if (cullModule.empty())
                cullModule = ctx.CreateShaderModule(
                    readFile(cullCsPath ? cullCsPath : kPlacementCullCsPath), "placementCullCS");
            if (prefixModule.empty())
                prefixModule = ctx.CreateShaderModule(
                    readFile(prefixCsPath ? prefixCsPath : kPlacementPrefixCsPath),
                    "placementPrefixCS");
            if (scatterModule.empty())
                scatterModule = ctx.CreateShaderModule(
                    readFile(scatterCsPath ? scatterCsPath : kPlacementScatterVisCsPath),
                    "placementScatterVisCS");
            if (buildModule.empty())
                buildModule = ctx.CreateShaderModule(
                    readFile(buildCsPath ? buildCsPath : kPlacementDrawBuildCsPath),
                    "placementDrawBuildCS");
        } catch (...) {
            return false;
        }
        if (cullModule.empty() || prefixModule.empty() || scatterModule.empty() ||
            buildModule.empty())
            return false;
        smvk::Shader c{
            .module = cullModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        cullProgram = {.shaders = {c}, .shaderCount = 1};
        smvk::Shader p{
            .module = prefixModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        prefixProgram = {.shaders = {p}, .shaderCount = 1};
        smvk::Shader s{
            .module = scatterModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        scatterProgram = {.shaders = {s}, .shaderCount = 1};
        smvk::Shader b{
            .module = buildModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        buildProgram = {.shaders = {b}, .shaderCount = 1};
        return true;
    }
    void Destroy() {
        cullProgram = smvk::ShaderProgram();
        prefixProgram = smvk::ShaderProgram();
        scatterProgram = smvk::ShaderProgram();
        buildProgram = smvk::ShaderProgram();
        cullModule = {};
        prefixModule = {};
        scatterModule = {};
        buildModule = {};
    }

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // programs, re-Ensure. Returns true when anything moved; the
    // released old handles ride `retired` for the caller's retirement
    // pass.
    [[nodiscard]] bool ReloadShaders(smvk::ResourceManager& ctx,
                                     std::vector<smvk::ShaderModuleHandle>& retired) {
        bool any = false;
        any |= SwapShaderModule(ctx, kPlacementCullCsPath, "placementCullCS", cullModule, retired);
        any |= SwapShaderModule(
            ctx, kPlacementPrefixCsPath, "placementPrefixCS", prefixModule, retired);
        any |= SwapShaderModule(
            ctx, kPlacementScatterVisCsPath, "placementScatterVisCS", scatterModule, retired);
        any |= SwapShaderModule(
            ctx, kPlacementDrawBuildCsPath, "placementDrawBuildCS", buildModule, retired);
        if (!any)
            return false;
        cullProgram = smvk::ShaderProgram();
        prefixProgram = smvk::ShaderProgram();
        scatterProgram = smvk::ShaderProgram();
        buildProgram = smvk::ShaderProgram();
        Ensure(ctx);
        return true;
    }

    // ---- Pass shells (buffer-hint edges order the chain) ----
    // cull: instances+count read; mask+bins RW (+ alive read when used).
    static smvk::RenderPass& AddCullPass(smvk::RenderGraph& rg,
                                         const PlacementPass& pass,
                                         uint32_t slot,
                                         const PlacementVisibleSet& vis,
                                         smvk::LogicalBufferHandle aliveLogical,
                                         smvk::LogicalBufferHandle renderViewsLogical) {
        smvk::RenderPass& rp = rg.AddComputePass("PlacementCull");
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(pass.instanceLogicals[slot], read);
        rp.AddBufferHint(pass.countLogicals[slot], read);
        if (!aliveLogical.empty())
            rp.AddBufferHint(aliveLogical, read);
        if (!renderViewsLogical.empty())
            rp.AddBufferHint(renderViewsLogical, read);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(vis.maskL, rw);
        rp.AddBufferHint(vis.binsL, rw);
        return rp;
    }
    // prefix: bins RW (reads counts, writes offsets/total).
    static smvk::RenderPass& AddPrefixPass(smvk::RenderGraph& rg, const PlacementVisibleSet& vis) {
        smvk::RenderPass& rp = rg.AddComputePass("PlacementPrefix");
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(vis.binsL, rw);
        return rp;
    }
    // scatter: instances+count+bins read; bins RW (appendNext) + visible RW.
    static smvk::RenderPass& AddScatterVisPass(smvk::RenderGraph& rg,
                                               const PlacementPass& pass,
                                               uint32_t slot,
                                               const PlacementVisibleSet& vis) {
        smvk::RenderPass& rp = rg.AddComputePass("PlacementScatterVisible");
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(pass.instanceLogicals[slot], read);
        rp.AddBufferHint(pass.countLogicals[slot], read);
        rp.AddBufferHint(vis.maskL, read);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(vis.binsL, rw);
        rp.AddBufferHint(vis.visibleL, rw);
        return rp;
    }
    // drawbuild: bins read; indirect WRITE. The kernel owns the COMPLETE
    // command (the prototype table rides the push) — it overwrites
    // every active command and never reads prior contents, so the
    // read|write hint would order a read that does not exist. The
    // downstream indirect draw's hint (IndirectCommandRead) pairs with
    // this write: the compute-write -> indirect-read barrier is
    // complete by construction (single writer per frame).
    static smvk::RenderPass& AddDrawBuildPass(smvk::RenderGraph& rg,
                                              const PlacementVisibleSet& vis) {
        smvk::RenderPass& rp = rg.AddComputePass("PlacementDrawBuild");
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(vis.binsL, read);
        smvk::BufferSyncRequest write{};
        write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
        write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(vis.indirectL, write);
        return rp;
    }

    // ---- Recording helpers (dispatch widths: the CPU-known capacity
    // upper bound — the kernels self-bound from the count buffer). ----
    static void PushAndDispatchCull(smvk::CommandBuffer& cmd,
                                    smvk::ShaderProgram& program,
                                    const PlacementCullPush& push,
                                    uint32_t capacity) {
        if (capacity == 0)
            return;
        assert(push.instances != 0 && push.count != 0 && push.mask != 0 && push.bins != 0);
        assert(push.renderViews != 0);
        assert(push.protoCount >= 1 && push.protoCount <= kPlacementMaxProtos);
        cmd.BindComputePipeline(program);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch(PlacementDispatchGroups(capacity), 1, 1);
    }
    static void PushAndDispatchPrefix(smvk::CommandBuffer& cmd,
                                      smvk::ShaderProgram& program,
                                      const PlacementCullPush& push) {
        cmd.BindComputePipeline(program);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch(1, 1, 1);
    }
    static void PushAndDispatchScatterVis(smvk::CommandBuffer& cmd,
                                          smvk::ShaderProgram& program,
                                          const PlacementScatterVisPush& push,
                                          uint32_t capacity) {
        if (capacity == 0)
            return;
        assert(push.instances != 0 && push.count != 0 && push.mask != 0 && push.bins != 0 &&
               push.visible != 0);
        cmd.BindComputePipeline(program);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch(PlacementDispatchGroups(capacity), 1, 1);
    }
    static void PushAndDispatchDrawBuild(smvk::CommandBuffer& cmd,
                                         smvk::ShaderProgram& program,
                                         const PlacementDrawBuildPush& push) {
        assert(push.bins != 0 && push.indirect != 0 && push.protoTable != 0);
        assert(push.protoCount >= 1 && push.protoCount <= kPlacementMaxProtos);
        cmd.BindComputePipeline(program);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch((push.protoCount + 63u) / 64u, 1, 1);
    }
};

// Pure-CPU fill (headless-testable): the per-proto conservative spheres
// come from the layer's cooked-mesh bounds (boundsMin/Max -> center +
// radius — never a made-up guard factor); the species distances from
// the prototypes' maxDrawDistance. BDAs are raw values the caller
// resolved (the PlacementPass slot + the PlacementVisibleSet + the
// app's render-view slab).
inline void FillCullPush(const PlacementSystem::LayerBinding& layer,
                         uint64_t instancesBDA,
                         uint64_t countBDA,
                         uint64_t maskBDA,
                         uint64_t binsBDA,
                         uint64_t aliveBDA,
                         uint64_t renderViewsBDA,
                         uint32_t renderViewIndex,
                         uint64_t protoTableBDA,
                         uint32_t protoCount,
                         const glm::vec3& camPos,
                         uint32_t cullFlags,
                         PlacementCullPush& out) {
    out = PlacementCullPush{};
    out.instances = instancesBDA;
    out.count = countBDA;
    out.mask = maskBDA;
    out.bins = binsBDA;
    out.alive = aliveBDA; // 0 = skip the alive test (CPU tiles)
    out.renderViews = renderViewsBDA;
    out.renderViewIndex = renderViewIndex;
    out.cullFlags = cullFlags;
    out.protoTable = protoTableBDA; // per-proto bounds + distances live here
    out.protoCount = protoCount == 0 ? 1 : protoCount;
    out.camPos = camPos;
    out.maxInstanceScale = layer.config.maxScale;
}

// ---- Mesh / heightfield domain GPU data -------------------------------
// Padded uploads (float4 positions/normals) + BDAs + params fill. The
// HLSL views (placement_domains.hlsli) interpret raw bytes; the float4
// padding keeps CPU/GPU array strides unambiguous by construction.

inline constexpr uint32_t kPlacementMaxMeshVerts = 65536;
inline constexpr uint32_t kPlacementMaxMeshTris = 131072;
inline constexpr uint32_t kPlacementMaxHfTexels = 1048576;

struct ScatterBDAs {
    uint64_t pos = 0, nrm = 0, uv = 0, idx = 0, prob = 0, alias = 0;
    uint64_t heights = 0;
};

struct PlacementMeshGpu {
    smvk::Holder<smvk::BufferHandle> pos, nrm, uv, idx, prob, alias;
    smvk::LogicalBufferHandle posL{}, nrmL{}, uvL{}, idxL{}, probL{}, aliasL{};
    uint32_t vertCount = 0;
    uint32_t triCount = 0;
    bool hasNormals = false;
    bool hasUVs = false;

    [[nodiscard]] bool Valid() const {
        return !pos.empty() && !idx.empty() && !prob.empty() && !alias.empty() && !posL.empty() &&
               !idxL.empty() && !probL.empty() && !aliasL.empty() && triCount > 0;
    }
    void Destroy(smvk::RenderGraph& rg) {
        for (smvk::LogicalBufferHandle l : {posL, nrmL, uvL, idxL, probL, aliasL})
            if (!l.empty())
                rg.FreeBuffer(l);
        posL = {};
        nrmL = {};
        uvL = {};
        idxL = {};
        probL = {};
        aliasL = {};
        pos = {};
        nrm = {};
        uv = {};
        idx = {};
        prob = {};
        alias = {};
        vertCount = triCount = 0;
        hasNormals = hasUVs = false;
    }

    // Uploads (converting vec3 -> float4). Builds the alias table when
    // missing. Returns false when the mesh exceeds GPU bounds or is empty.
    bool Upload(smvk::ResourceManager& ctx, smvk::RenderGraph& rg, PlacementMeshData& mesh) {
        Destroy(rg);
        const size_t tris = mesh.triangleCount();
        if (tris == 0 || tris > kPlacementMaxMeshTris)
            return false;
        if (mesh.positions.empty())
            return false;
        uint32_t maxIdx = 0;
        for (uint32_t i : mesh.indices)
            maxIdx = maxIdx > i ? maxIdx : i;
        const uint32_t verts = maxIdx + 1;
        if (verts == 0 || verts > kPlacementMaxMeshVerts)
            return false;
        if (!mesh.hasAlias())
            BuildMeshAliasTable(mesh);
        hasNormals = mesh.normals.size() > maxIdx;
        hasUVs = mesh.uvs.size() > maxIdx;

        std::vector<glm::vec4> pos4(verts, glm::vec4(0.0f));
        for (uint32_t v = 0; v < verts && v < mesh.positions.size(); ++v)
            pos4[v] = glm::vec4(mesh.positions[v], 0.0f);
        std::vector<glm::vec4> nrm4;
        if (hasNormals) {
            nrm4.assign(verts, glm::vec4(0, 1, 0, 0));
            for (uint32_t v = 0; v < verts; ++v)
                nrm4[v] = glm::vec4(mesh.normals[v], 0.0f);
        }
        std::vector<glm::vec2> uv2;
        if (hasUVs) {
            uv2.assign(verts, glm::vec2(0.0f));
            for (uint32_t v = 0; v < verts; ++v)
                uv2[v] = mesh.uvs[v];
        }
        auto make = [&](size_t bytes, const char* name) {
            smvk::Holder<smvk::BufferHandle> b =
                ctx.CreateBuffer(bytes, smvk::BufferType_Storage, name);
            return b;
        };
        pos = make(sizeof(glm::vec4) * verts, "placement mesh pos");
        nrm = hasNormals ? make(sizeof(glm::vec4) * verts, "placement mesh nrm")
                         : smvk::Holder<smvk::BufferHandle>{};
        uv = hasUVs ? make(sizeof(glm::vec2) * verts, "placement mesh uv")
                    : smvk::Holder<smvk::BufferHandle>{};
        idx = make(sizeof(uint32_t) * tris * 3, "placement mesh idx");
        prob = make(sizeof(float) * tris, "placement mesh prob");
        alias = make(sizeof(uint32_t) * tris, "placement mesh alias");
        if (pos.empty() || idx.empty() || prob.empty() || alias.empty() ||
            (hasNormals && nrm.empty()) || (hasUVs && uv.empty())) {
            smvk::OnResourceExhaustion("placement mesh domain buffers");
            return false;
        }
        posL = rg.AddExternalBuffer(pos, "placement mesh pos");
        nrmL = hasNormals ? rg.AddExternalBuffer(nrm, "placement mesh nrm")
                          : smvk::LogicalBufferHandle{};
        uvL = hasUVs ? rg.AddExternalBuffer(uv, "placement mesh uv") : smvk::LogicalBufferHandle{};
        idxL = rg.AddExternalBuffer(idx, "placement mesh idx");
        probL = rg.AddExternalBuffer(prob, "placement mesh prob");
        aliasL = rg.AddExternalBuffer(alias, "placement mesh alias");
        if (posL.empty() || idxL.empty() || probL.empty() || aliasL.empty()) {
            smvk::OnResourceExhaustion("placement mesh domain logicals");
            return false;
        }
        ctx.UploadDataToBuffer(pos,
                               pos4.data(),
                               sizeof(glm::vec4) * verts,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        if (hasNormals)
            ctx.UploadDataToBuffer(nrm,
                                   nrm4.data(),
                                   sizeof(glm::vec4) * verts,
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   0);
        if (hasUVs)
            ctx.UploadDataToBuffer(uv,
                                   uv2.data(),
                                   sizeof(glm::vec2) * verts,
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   0);
        ctx.UploadDataToBuffer(idx,
                               mesh.indices.data(),
                               sizeof(uint32_t) * tris * 3,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        ctx.UploadDataToBuffer(prob,
                               mesh.aliasProb.data(),
                               sizeof(float) * tris,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        ctx.UploadDataToBuffer(alias,
                               mesh.aliasIndex.data(),
                               sizeof(uint32_t) * tris,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        vertCount = verts;
        triCount = (uint32_t)tris;
        return true;
    }

    ScatterBDAs Addresses(smvk::ResourceManager& ctx) const {
        ScatterBDAs b;
        b.pos = ctx.GetBufferDeviceAddress(pos);
        b.nrm = hasNormals ? ctx.GetBufferDeviceAddress(nrm) : 0;
        b.uv = hasUVs ? ctx.GetBufferDeviceAddress(uv) : 0;
        b.idx = ctx.GetBufferDeviceAddress(idx);
        b.prob = ctx.GetBufferDeviceAddress(prob);
        b.alias = ctx.GetBufferDeviceAddress(alias);
        return b;
    }
    // Read-only logicals for scatter-pass hints (null entries skipped).
    std::vector<smvk::LogicalBufferHandle> ReadLogicals() const {
        std::vector<smvk::LogicalBufferHandle> out;
        for (smvk::LogicalBufferHandle l : {posL, nrmL, uvL, idxL, probL, aliasL})
            if (!l.empty())
                out.push_back(l);
        return out;
    }
};

// Painted point-cloud GPU data: two tightly packed float4 arrays with
// the same BDA format as mesh vertices, but no triangles or alias table.
// PointCount is exactly the number of independent candidate positions.
struct PlacementPointCloudGpu {
    smvk::Holder<smvk::BufferHandle> positions, normals;
    smvk::LogicalBufferHandle positionsL{}, normalsL{};
    uint32_t pointCount = 0;
    bool hasNormals = false;

    [[nodiscard]] bool Valid() const {
        return pointCount > 0 && !positions.empty() && !positionsL.empty() &&
               (!hasNormals || (!normals.empty() && !normalsL.empty()));
    }
    void Destroy(smvk::RenderGraph& rg) {
        if (!positionsL.empty())
            rg.FreeBuffer(positionsL);
        if (!normalsL.empty())
            rg.FreeBuffer(normalsL);
        positionsL = {};
        normalsL = {};
        positions = {};
        normals = {};
        pointCount = 0;
        hasNormals = false;
    }
    bool Upload(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                const PlacementPointCloudData& cloud) {
        Destroy(rg);
        // PlacementPosBuffer in HLSL has exactly 65,536 float4 slots.
        if (!cloud.valid() || cloud.positions.size() > kPlacementMaxTileInstances)
            return false;
        const size_t count = cloud.positions.size();
        std::vector<glm::vec4> packed(count);
        for (size_t i = 0; i < count; ++i) {
            const glm::vec3 p = cloud.positions[i];
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
                return false;
            packed[i] = glm::vec4(p, 0.0f);
        }
        positions = ctx.CreateBuffer(
            sizeof(glm::vec4) * count, smvk::BufferType_Storage, "placement point cloud");
        hasNormals = !cloud.normals.empty();
        if (hasNormals) {
            for (size_t i = 0; i < count; ++i) {
                const glm::vec3 n = cloud.normals[i];
                if (!std::isfinite(n.x) || !std::isfinite(n.y) || !std::isfinite(n.z))
                    return false;
                packed[i] = glm::vec4(n, 0.0f);
            }
            normals = ctx.CreateBuffer(
                sizeof(glm::vec4) * count, smvk::BufferType_Storage, "placement point normals");
        }
        if (positions.empty() || (hasNormals && normals.empty())) {
            smvk::OnResourceExhaustion("placement point domain buffers");
            Destroy(rg);
            return false;
        }
        positionsL = rg.AddExternalBuffer(positions, "placement point cloud");
        if (hasNormals)
            normalsL = rg.AddExternalBuffer(normals, "placement point normals");
        if (positionsL.empty() || (hasNormals && normalsL.empty())) {
            smvk::OnResourceExhaustion("placement point domain logicals");
            Destroy(rg);
            return false;
        }
        // Normals were packed over the scratch above; rebuild positions for
        // the first upload so the data stays source-of-truth even with normals.
        for (size_t i = 0; i < count; ++i)
            packed[i] = glm::vec4(cloud.positions[i], 0.0f);
        ctx.UploadDataToBuffer(positions,
                               packed.data(),
                               sizeof(glm::vec4) * count,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        if (hasNormals) {
            for (size_t i = 0; i < count; ++i)
                packed[i] = glm::vec4(cloud.normals[i], 0.0f);
            ctx.UploadDataToBuffer(normals,
                                   packed.data(),
                                   sizeof(glm::vec4) * count,
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   0);
        }
        pointCount = uint32_t(count);
        return true;
    }
    ScatterBDAs Addresses(smvk::ResourceManager& ctx) const {
        ScatterBDAs b{};
        b.pos = ctx.GetBufferDeviceAddress(positions);
        b.nrm = hasNormals ? ctx.GetBufferDeviceAddress(normals) : 0;
        return b;
    }
    std::vector<smvk::LogicalBufferHandle> ReadLogicals() const {
        std::vector<smvk::LogicalBufferHandle> out;
        if (!positionsL.empty())
            out.push_back(positionsL);
        if (!normalsL.empty())
            out.push_back(normalsL);
        return out;
    }
};

struct PlacementHeightfieldGpu {
    smvk::Holder<smvk::BufferHandle> heights;
    smvk::LogicalBufferHandle heightsL{};
    uint32_t w = 0, h = 0;

    [[nodiscard]] bool Valid() const {
        return !heights.empty() && !heightsL.empty() && w >= 2 && h >= 2;
    }
    void Destroy(smvk::RenderGraph& rg) {
        if (!heightsL.empty())
            rg.FreeBuffer(heightsL);
        heightsL = {};
        heights = {};
        w = h = 0;
    }
    bool Upload(smvk::ResourceManager& ctx, smvk::RenderGraph& rg, const HeightfieldData& hf) {
        Destroy(rg);
        if (!hf.valid())
            return false;
        if ((uint64_t)hf.width * hf.height > kPlacementMaxHfTexels)
            return false;
        heights = ctx.CreateBuffer(
            sizeof(float) * hf.heights.size(), smvk::BufferType_Storage, "placement heightfield");
        if (heights.empty()) {
            smvk::OnResourceExhaustion("placement heightfield buffer");
            return false;
        }
        heightsL = rg.AddExternalBuffer(heights, "placement heightfield");
        if (heightsL.empty()) {
            smvk::OnResourceExhaustion("placement heightfield logical");
            return false;
        }
        ctx.UploadDataToBuffer(heights,
                               hf.heights.data(),
                               sizeof(float) * hf.heights.size(),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        w = hf.width;
        h = hf.height;
        return true;
    }
    uint64_t Address(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(heights);
    }
};

// The device-side PlacementDomainParams home for the scatter kernels
// (mesh + heightfield): one small buffer, uploaded per (layer, domain
// binding) change — NOT per frame. The scatter push addresses it by BDA
// (the 64B push budget carries nothing inline).
struct PlacementParamsGpu {
    smvk::Holder<smvk::BufferHandle> params;
    smvk::LogicalBufferHandle logical{};

    [[nodiscard]] bool Valid() const {
        return !params.empty() && !logical.empty();
    }
    void Destroy(smvk::RenderGraph& rg) {
        if (!logical.empty())
            rg.FreeBuffer(logical);
        logical = {};
        params = {};
    }
    bool Upload(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                PlacementDomainParams p,
                const PlacementSpline* spline = nullptr) {
        Destroy(rg);
        // Keep the arc table in the same immutable tile allocation. Its BDA
        // shares the existing graph dependency and retirement of the params.
        constexpr size_t offset = (sizeof(p) + 15u) & ~size_t(15);
        static_assert(sizeof(glm::vec4) == 16);
        const auto path = spline ? spline->packed() : std::span<const glm::vec4>{};
        if (((p.flags & kPlacementFlag_Spline) != 0) != bool(spline) ||
            (spline && (!spline->valid() || path.size() != p.vertCount)))
            return false;
        params = ctx.CreateBuffer(spline ? offset + path.size_bytes() : sizeof(p),
                                  smvk::BufferType_Storage,
                                  "placement scatter params");
        if (params.empty()) {
            smvk::OnResourceExhaustion("placement scatter params buffer");
            return false;
        }
        logical = rg.AddExternalBuffer(params, "placement scatter params");
        if (logical.empty()) {
            smvk::OnResourceExhaustion("placement scatter params logical");
            return false;
        }
        if (spline) {
            const auto address = ctx.GetBufferDeviceAddress(params);
            if (!address)
                return false;
            p.posBDA = address + offset;
            ctx.UploadDataToBuffer(params,
                                   path.data(),
                                   path.size_bytes(),
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   offset);
        }
        ctx.UploadDataToBuffer(params,
                               &p,
                               sizeof(p),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        return true;
    }
    uint64_t Address(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(params);
    }
};

// Pure-CPU params fill (headless-testable; BDAs wired by the caller from
// the structs above + PlacementPass slot addresses). PR02: the program
// view carries the field SSA; an invalid program refuses (explicit CPU
// fallback, never a silent approximation). Grid layers use their own
// kernel/push (BuildTilePush) and refuse here, as before.
inline bool FillScatterParams(const PlacementSystem::LayerBinding& layer,
                              const PlacementProgramView& program,
                              const PlacementEcoView& eco,
                              const ScatterBDAs& bdas,
                              PlacementDomainParams& out) {
    if (!program.Valid() || (layer.spline && layer.domainKind != DomainKind::Heightfield))
        return false;
    // The eco gate: a program that READS the painted layer refuses
    // when the LAYER carries no mask or the view is unresolved
    // (never a silent zero density).
    if (ProgramUsesEcotopeMask(layer.program) && (!layer.ecotope || !eco.Valid()))
        return false;
    out = PlacementDomainParams{};
    out.densityScale = layer.config.densityScale;
    out.instrBDA = program.instrBDA;
    out.instrCount = program.instrCount;
    out.acceptIndex = program.acceptIndex;
    // The ecotope-mask tail (PR04: the painted layer).
    out.ecoBDA = eco.bda;
    out.ecoW = eco.w;
    out.ecoH = eco.h;
    out.ecoChannels = eco.channels;
    out.ecoOX = eco.ox;
    out.ecoOZ = eco.oz;
    out.ecoSX = eco.sx;
    out.ecoSZ = eco.sz;
    out.minScale = layer.config.minScale;
    out.maxScale = layer.config.maxScale;
    out.slopeToRock = layer.config.slopeToRock ? 1u : 0u;
    out.slopeThresholdDeg = layer.config.slopeThresholdDeg;
    const size_t n = layer.prototypes.size() > 8 ? 8 : layer.prototypes.size();
    out.protoCount = (uint32_t)(n == 0 ? 1 : n);
    for (size_t i = 0; i < n; ++i)
        out.weights[i] = layer.prototypes.at(i).weight;
    if (n == 0)
        out.weights[0] = 1.0f;
    if (layer.domainKind == DomainKind::MeshSurface && layer.mesh) {
        out.domainKind = kPlacementScatterDomain_Mesh;
        out.triCount = (uint32_t)layer.mesh->triangleCount();
        uint32_t maxIdx = 0;
        for (uint32_t i : layer.mesh->indices)
            maxIdx = maxIdx > i ? maxIdx : i;
        out.vertCount = maxIdx + 1;
        if (!layer.mesh->normals.empty())
            out.flags |= kPlacementFlag_HasNormals;
        if (!layer.mesh->uvs.empty())
            out.flags |= kPlacementFlag_HasUVs;
        out.posBDA = bdas.pos;
        out.nrmBDA = bdas.nrm;
        out.uvBDA = bdas.uv;
        out.idxBDA = bdas.idx;
        out.probBDA = bdas.prob;
        out.aliasBDA = bdas.alias;
        return out.triCount > 0;
    }
    if (layer.domainKind == DomainKind::PointCloud && layer.pointCloud) {
        if (!layer.pointCloud->valid() ||
            layer.pointCloud->pointCount() > kPlacementMaxTileInstances || bdas.pos == 0 ||
            (!layer.pointCloud->normals.empty() && bdas.nrm == 0))
            return false;
        out.domainKind = kPlacementScatterDomain_PointCloud;
        out.vertCount = layer.pointCloud->pointCount();
        out.posBDA = bdas.pos;
        out.nrmBDA = bdas.nrm;
        if (!layer.pointCloud->normals.empty())
            out.flags |= kPlacementFlag_HasNormals;
        return true;
    }
    if (layer.domainKind == DomainKind::Heightfield && layer.heightfield &&
        layer.heightfield->field) {
        const HeightfieldData* hf = layer.heightfield->field;
        out.domainKind = kPlacementScatterDomain_Heightfield;
        out.heightsBDA = bdas.heights;
        out.hfW = hf->width;
        out.hfH = hf->height;
        out.hfOX = hf->origin.x;
        out.hfOZ = hf->origin.z;
        out.hfSX = hf->spacing.x;
        out.hfSZ = hf->spacing.y;
        out.extMinX = layer.heightfield->extentMin.x;
        out.extMinZ = layer.heightfield->extentMin.y;
        out.extMaxX = layer.heightfield->extentMax.x;
        out.extMaxZ = layer.heightfield->extentMax.y;
        if (layer.spline) {
            if (!layer.spline->valid() || !bdas.heights ||
                layer.config.candidatesPerTile > kPlacementMaxTileInstances)
                return false;
            out.flags |= kPlacementFlag_Spline;
            if (layer.spline->settings().bothSides)
                out.flags |= kPlacementFlag_MirrorOffset;
            if (layer.spline->settings().align)
                out.flags |= kPlacementFlag_AlignSpline;
            out.vertCount = uint32_t(layer.spline->packed().size());
        }
        return hf->valid();
    }
    return false;
}

inline bool BuildScatterPush(const PlacementSystem::LayerBinding& layer,
                             TileID tile,
                             uint64_t instancesBDA,
                             uint64_t countBDA,
                             uint64_t paramsBDA,
                             PlacementScatterPush& out) {
    out = PlacementScatterPush{};
    out.outInstances = instancesBDA;
    out.outCount = countBDA;
    out.params = paramsBDA;
    if (layer.spline && layer.spline->settings().area)
        out.flags |= 2u;
    out.seedLo = (uint32_t)(layer.program.graphSeed & 0xFFFFFFFFull);
    out.seedHi = (uint32_t)(layer.program.graphSeed >> 32);
    out.nodeId = layer.program.nodeId;
    out.candidateCount =
        layer.domainKind == DomainKind::PointCloud
            ? (layer.pointCloud && layer.pointCloud->tile == tile ? layer.pointCloud->pointCount()
                                                                  : 0u)
            : layer.config.candidatesPerTile;
    out.tileX = tile.x;
    out.tileY = tile.y;
    out.tileZ = tile.z;
    return true;
}

// Scatter program management: mesh + heightfield tile kernels. Lives
// outside PlacementPass (which owns the tile slots) because domain data
// has its own lifetime (asset-cooked, shared across slots).
struct PlacementScatterPrograms {
    smvk::Holder<smvk::ShaderModuleHandle> meshModule, hfModule, pointModule;
    smvk::ShaderProgram meshProgram{}, hfProgram{}, pointProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> fieldsModule;
    smvk::ShaderProgram fieldsProgram{};

    // Load only for a requested field experiment. The original module stays
    // resident for ineligible graphs and for rollback after a layer edit.
    bool fieldsCanopy = false;
    bool EnsureFields(smvk::ResourceManager& ctx, bool canopy = false) {
        if (!fieldsModule.empty() && fieldsCanopy != canopy)
            return false;
        if (fieldsModule.empty()) {
            try {
                fieldsModule = ctx.CreateShaderModule(
                    readFile(canopy ? kPlacementCanopyCsPath : kPlacementHfFieldsCsPath),
                    canopy ? "placementCanopyMaskCS" : "placementHfFieldsCS");
            } catch (...) {
                return false;
            }
            if (fieldsModule.empty()) {
                smvk::OnResourceExhaustion("placement field shader");
                return false;
            }
        }
        fieldsCanopy = canopy;
        smvk::Shader cs{
            .module = fieldsModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        fieldsProgram = {.shaders = {cs}, .shaderCount = 1};
        return true;
    }

    [[nodiscard]] bool Valid() const {
        return meshProgram.shaderCount != 0 && hfProgram.shaderCount != 0 &&
               pointProgram.shaderCount != 0 && !meshModule.empty() && !hfModule.empty() &&
               !pointModule.empty();
    }
    bool Ensure(smvk::ResourceManager& ctx,
                const char* meshCsPath = kPlacementMeshTileCsPath,
                const char* hfCsPath = kPlacementHfTileCsPath,
                const char* pointCsPath = kPlacementPointTileCsPath) {
        if (Valid())
            return true;
        try {
            if (meshModule.empty())
                meshModule = ctx.CreateShaderModule(
                    readFile(meshCsPath ? meshCsPath : kPlacementMeshTileCsPath),
                    "placementMeshTileCS");
            if (hfModule.empty())
                hfModule = ctx.CreateShaderModule(
                    readFile(hfCsPath ? hfCsPath : kPlacementHfTileCsPath), "placementHfTileCS");
            if (pointModule.empty())
                pointModule = ctx.CreateShaderModule(
                    readFile(pointCsPath ? pointCsPath : kPlacementPointTileCsPath),
                    "placementPointTileCS");
        } catch (...) {
            return false;
        }
        if (meshModule.empty() || hfModule.empty() || pointModule.empty())
            return false;
        smvk::Shader mcs{
            .module = meshModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        meshProgram = {.shaders = {mcs}, .shaderCount = 1};
        smvk::Shader hcs{
            .module = hfModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        hfProgram = {.shaders = {hcs}, .shaderCount = 1};
        smvk::Shader pcs{
            .module = pointModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        pointProgram = {.shaders = {pcs}, .shaderCount = 1};
        return true;
    }
    void Destroy() {
        meshProgram = smvk::ShaderProgram();
        hfProgram = smvk::ShaderProgram();
        pointProgram = smvk::ShaderProgram();
        fieldsProgram = smvk::ShaderProgram();
        fieldsModule = {};
        fieldsCanopy = false;
        meshModule = {};
        hfModule = {};
        pointModule = {};
    }

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // programs, re-Ensure. Returns true when anything moved; the
    // released old handles ride `retired` for the caller's retirement
    // pass.
    [[nodiscard]] bool ReloadShaders(smvk::ResourceManager& ctx,
                                     std::vector<smvk::ShaderModuleHandle>& retired) {
        bool any = false;
        any |= SwapShaderModule(
            ctx, kPlacementMeshTileCsPath, "placementMeshTileCS", meshModule, retired);
        any |=
            SwapShaderModule(ctx, kPlacementHfTileCsPath, "placementHfTileCS", hfModule, retired);
        any |= SwapShaderModule(
            ctx, kPlacementPointTileCsPath, "placementPointTileCS", pointModule, retired);
        if (!fieldsModule.empty() &&
            SwapShaderModule(ctx,
                             fieldsCanopy ? kPlacementCanopyCsPath : kPlacementHfFieldsCsPath,
                             fieldsCanopy ? "placementCanopyMaskCS" : "placementHfFieldsCS",
                             fieldsModule,
                             retired)) {
            EnsureFields(ctx, fieldsCanopy);
            any = true;
        }
        if (!any)
            return false;
        meshProgram = smvk::ShaderProgram();
        hfProgram = smvk::ShaderProgram();
        pointProgram = smvk::ShaderProgram();
        Ensure(ctx);
        return true;
    }
    // Scatter eval pass shell over a PlacementPass tile slot: slot buffers
    // RW + domain/params buffers read-only (rendergraph emits the edges).
    static smvk::RenderPass& AddScatterPass(
        smvk::RenderGraph& rg,
        const PlacementPass& pass,
        uint32_t slot,
        const std::vector<smvk::LogicalBufferHandle>& domainReads,
        smvk::LogicalBufferHandle paramsLogical,
        const char* name = "PlacementScatter") {
        assert(pass.Valid() && slot < pass.tileSlots);
        smvk::RenderPass& rp = rg.AddComputePass(name);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(pass.instanceLogicals[slot], rw);
        rp.AddBufferHint(pass.countLogicals[slot], rw);
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        for (smvk::LogicalBufferHandle l : domainReads)
            if (!l.empty())
                rp.AddBufferHint(l, read);
        if (!paramsLogical.empty())
            rp.AddBufferHint(paramsLogical, read);
        return rp;
    }
    // Recording helper (mirrors PlacementPass::PushAndDispatch). Same
    // dispatch-setup contract: asserts the output/params BDAs and the
    // candidate count before any dispatch is recorded.
    static void PushAndDispatchScatter(smvk::CommandBuffer& cmd,
                                       smvk::ShaderProgram& program,
                                       const PlacementScatterPush& push) {
        if (push.candidateCount == 0)
            return;
        assert(push.outInstances != 0 && "placement scatter: null instances BDA");
        assert(push.outCount != 0 && "placement scatter: null count BDA");
        assert(push.params != 0 && "placement scatter: null params BDA");
        cmd.BindComputePipeline(program);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch(PlacementDispatchGroups(push.candidateCount), 1, 1);
    }
};

// ---- GPU min-distance constraint --------------------------------------
// Scratch + programs + pass shells for the build/elect/kill trio. One
// shared scratch set (tile-gen dispatches are sequential per queue).
// Consume contract: instances + flag2[].y (alive) masks; compaction to a
// dense list happens at consume time (readback filter or cull kernel).
struct PlacementConstraint {
    uint32_t maxInstances = kPlacementConMaxInstances;
    uint32_t maxCells = kPlacementConMaxCells;

    smvk::Holder<smvk::BufferHandle> headBuffer, nextBuffer, flag2Buffer, paramsBuffer;
    smvk::LogicalBufferHandle headLogical{}, nextLogical{}, flag2Logical{}, paramsLogical{};

    smvk::Holder<smvk::ShaderModuleHandle> buildModule, electModule, killModule;
    smvk::ShaderProgram buildProgram{}, electProgram{}, killProgram{};

    [[nodiscard]] bool Valid() const {
        return !headBuffer.empty() && !nextBuffer.empty() && !flag2Buffer.empty() &&
               !paramsBuffer.empty() && !headLogical.empty() && !nextLogical.empty() &&
               !flag2Logical.empty() && !paramsLogical.empty();
    }
    [[nodiscard]] bool ShadersValid() const {
        return buildProgram.shaderCount != 0 && electProgram.shaderCount != 0 &&
               killProgram.shaderCount != 0 && !buildModule.empty() && !electModule.empty() &&
               !killModule.empty();
    }

    bool EnsureShaders(smvk::ResourceManager& ctx,
                       const char* buildCsPath = kPlacementConBuildCsPath,
                       const char* electCsPath = kPlacementConElectCsPath,
                       const char* killCsPath = kPlacementConKillCsPath) {
        if (ShadersValid())
            return true;
        try {
            if (buildModule.empty())
                buildModule = ctx.CreateShaderModule(
                    readFile(buildCsPath ? buildCsPath : kPlacementConBuildCsPath),
                    "placementConBuildCS");
            if (electModule.empty())
                electModule = ctx.CreateShaderModule(
                    readFile(electCsPath ? electCsPath : kPlacementConElectCsPath),
                    "placementConElectCS");
            if (killModule.empty())
                killModule = ctx.CreateShaderModule(
                    readFile(killCsPath ? killCsPath : kPlacementConKillCsPath),
                    "placementConKillCS");
        } catch (...) {
            return false;
        }
        if (buildModule.empty() || electModule.empty() || killModule.empty())
            return false;
        smvk::Shader b{
            .module = buildModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        buildProgram = {.shaders = {b}, .shaderCount = 1};
        smvk::Shader e{
            .module = electModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        electProgram = {.shaders = {e}, .shaderCount = 1};
        smvk::Shader k{
            .module = killModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        killProgram = {.shaders = {k}, .shaderCount = 1};
        return true;
    }

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // programs, re-Ensure. Returns true when anything moved; the
    // released old handles ride `retired` for the caller's retirement
    // pass.
    [[nodiscard]] bool ReloadShaders(smvk::ResourceManager& ctx,
                                     std::vector<smvk::ShaderModuleHandle>& retired) {
        bool any = false;
        any |= SwapShaderModule(
            ctx, kPlacementConBuildCsPath, "placementConBuildCS", buildModule, retired);
        any |= SwapShaderModule(
            ctx, kPlacementConElectCsPath, "placementConElectCS", electModule, retired);
        any |= SwapShaderModule(
            ctx, kPlacementConKillCsPath, "placementConKillCS", killModule, retired);
        if (!any)
            return false;
        buildProgram = smvk::ShaderProgram();
        electProgram = smvk::ShaderProgram();
        killProgram = smvk::ShaderProgram();
        EnsureShaders(ctx);
        return true;
    }

    bool Create(smvk::ResourceManager& ctx,
                smvk::RenderGraph& rg,
                uint32_t maxInst = kPlacementConMaxInstances,
                uint32_t cells = kPlacementConMaxCells) {
        if (maxInst == 0 || cells == 0)
            return false;
        Destroy(rg);
        smvk::Holder<smvk::BufferHandle> head = ctx.CreateBuffer(
            sizeof(uint32_t) * cells, smvk::BufferType_Storage, "placement con head");
        smvk::Holder<smvk::BufferHandle> next = ctx.CreateBuffer(
            sizeof(uint32_t) * maxInst, smvk::BufferType_Storage, "placement con next");
        smvk::Holder<smvk::BufferHandle> flag2 = ctx.CreateBuffer(
            sizeof(uint32_t) * 2 * maxInst, smvk::BufferType_Storage, "placement con flags");
        smvk::Holder<smvk::BufferHandle> prm = ctx.CreateBuffer(
            sizeof(PlacementConParams), smvk::BufferType_Storage, "placement con params");
        if (head.empty() || next.empty() || flag2.empty() || prm.empty()) {
            smvk::OnResourceExhaustion("placement constraint buffers");
            return false;
        }
        smvk::LogicalBufferHandle headL = rg.AddExternalBuffer(head, "placement con head");
        smvk::LogicalBufferHandle nextL = rg.AddExternalBuffer(next, "placement con next");
        smvk::LogicalBufferHandle flag2L = rg.AddExternalBuffer(flag2, "placement con flags");
        smvk::LogicalBufferHandle prmL = rg.AddExternalBuffer(prm, "placement con params");
        if (headL.empty() || nextL.empty() || flag2L.empty() || prmL.empty()) {
            rg.FreeBuffer(headL);
            rg.FreeBuffer(nextL);
            rg.FreeBuffer(flag2L);
            rg.FreeBuffer(prmL);
            smvk::OnResourceExhaustion("placement constraint logicals");
            return false;
        }
        maxInstances = maxInst;
        maxCells = cells;
        headBuffer = std::move(head);
        nextBuffer = std::move(next);
        flag2Buffer = std::move(flag2);
        paramsBuffer = std::move(prm);
        headLogical = headL;
        nextLogical = nextL;
        flag2Logical = flag2L;
        paramsLogical = prmL;
        Clear(ctx);
        return EnsureShaders(ctx);
    }

    void Destroy(smvk::RenderGraph& rg) {
        for (smvk::LogicalBufferHandle l : {headLogical, nextLogical, flag2Logical, paramsLogical})
            if (!l.empty())
                rg.FreeBuffer(l);
        headLogical = {};
        nextLogical = {};
        flag2Logical = {};
        paramsLogical = {};
        headBuffer = {};
        nextBuffer = {};
        flag2Buffer = {};
        paramsBuffer = {};
        // (smvk::ShaderProgram() - the paren value-init form: GCC rejects the
        // brace temporary; see the NOTE at struct smvk::ShaderProgram in smvk.h.)
        buildProgram = smvk::ShaderProgram();
        electProgram = smvk::ShaderProgram();
        killProgram = smvk::ShaderProgram();
        buildModule = {};
        electModule = {};
        killModule = {};
    }

    // Primes scratch: head=EMPTY, next=0, flag2=0 (~2MB uploads; tile-gen
    // cadence only, never per-frame).
    void Clear(smvk::ResourceManager& ctx) const {
        assert(Valid());
        std::vector<uint32_t> empty(maxCells, 0xFFFFFFFFu);
        ctx.UploadDataToBuffer(headBuffer,
                               empty.data(),
                               sizeof(uint32_t) * maxCells,
                               smvk::PipelineStageBit_Transfer,
                               smvk::AccessFlags::TransferWrite,
                               0,
                               0);
        std::vector<uint32_t> zeros(maxInstances * 2, 0);
        ctx.UploadDataToBuffer(nextBuffer,
                               zeros.data(),
                               sizeof(uint32_t) * maxInstances,
                               smvk::PipelineStageBit_Transfer,
                               smvk::AccessFlags::TransferWrite,
                               0,
                               0);
        ctx.UploadDataToBuffer(flag2Buffer,
                               zeros.data(),
                               sizeof(uint32_t) * maxInstances * 2,
                               smvk::PipelineStageBit_Transfer,
                               smvk::AccessFlags::TransferWrite,
                               0,
                               0);
    }

    void UploadParams(smvk::ResourceManager& ctx, const PlacementConParams& p) const {
        assert(Valid());
        ctx.UploadDataToBuffer(paramsBuffer,
                               &p,
                               sizeof(p),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
    }

    uint64_t HeadAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(headBuffer);
    }
    uint64_t NextAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(nextBuffer);
    }
    uint64_t Flag2Address(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(flag2Buffer);
    }
    uint64_t ParamsAddress(smvk::ResourceManager& ctx) const {
        return ctx.GetBufferDeviceAddress(paramsBuffer);
    }

    // Pass shells. Barrier edges (rendergraph-emitted):
    //   build: instances+countBuf+params read; head/next RW.
    //   elect: instances+head+next+countBuf+params read; flag2 RW.
    //   kill:  instances+head+next+flag2+countBuf+params read... flag2 is
    //          read (.x snapshot) AND written (.y) -> RW hint. The .x
    //          snapshot is stable because elect completed (pass edge) and
    //          kill never writes .x.
    static smvk::RenderPass& AddBuildPass(smvk::RenderGraph& rg,
                                          const PlacementConstraint& con,
                                          smvk::LogicalBufferHandle instancesLogical,
                                          smvk::LogicalBufferHandle countLogical,
                                          const char* name = "PlacementConBuild") {
        smvk::RenderPass& rp = rg.AddComputePass(name);
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(instancesLogical, read);
        rp.AddBufferHint(countLogical, read);
        rp.AddBufferHint(con.paramsLogical, read);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(con.headLogical, rw);
        rp.AddBufferHint(con.nextLogical, rw);
        return rp;
    }
    static smvk::RenderPass& AddElectPass(smvk::RenderGraph& rg,
                                          const PlacementConstraint& con,
                                          smvk::LogicalBufferHandle instancesLogical,
                                          smvk::LogicalBufferHandle countLogical,
                                          smvk::LogicalBufferHandle flag2Logical,
                                          const char* name = "PlacementConElect") {
        smvk::RenderPass& rp = rg.AddComputePass(name);
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(instancesLogical, read);
        rp.AddBufferHint(countLogical, read);
        rp.AddBufferHint(con.paramsLogical, read);
        rp.AddBufferHint(con.headLogical, read);
        rp.AddBufferHint(con.nextLogical, read);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(flag2Logical, rw);
        return rp;
    }
    static smvk::RenderPass& AddKillPass(smvk::RenderGraph& rg,
                                         const PlacementConstraint& con,
                                         smvk::LogicalBufferHandle instancesLogical,
                                         smvk::LogicalBufferHandle countLogical,
                                         smvk::LogicalBufferHandle flag2Logical,
                                         const char* name = "PlacementConKill") {
        smvk::RenderPass& rp = rg.AddComputePass(name);
        smvk::BufferSyncRequest read{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(instancesLogical, read);
        rp.AddBufferHint(countLogical, read);
        rp.AddBufferHint(con.paramsLogical, read);
        rp.AddBufferHint(con.headLogical, read);
        rp.AddBufferHint(con.nextLogical, read);
        smvk::BufferSyncRequest rw{};
        rw.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
        rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        rp.AddBufferHint(flag2Logical, rw);
        return rp;
    }

    static void PushAndDispatchCon(smvk::CommandBuffer& cmd,
                                   smvk::ShaderProgram& program,
                                   const PlacementConPush& push,
                                   uint32_t count) {
        if (count == 0)
            return;
        cmd.BindComputePipeline(program);
        cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::All);
        cmd.Dispatch((count + 63) / 64, 1, 1);
    }

    // GPU eligibility: bounded grid-layer volumes with dims fitting the
    // scratch grid. Anything else (mesh overshoot, tiny spacings) falls
    // back to the CPU constraint — same result class, caller decides.
    static bool VolumeFitsGpu(const ConstraintVolume& vol) {
        // Head cells are FLATTENED in the shader. There is no 64-cell
        // limit on individual axes, only the allocation's total capacity.
        // Support e.g. a 66x4x66 tile at 1m spacing without increasing
        // GPU memory; divide before multiplying to avoid integer overflow.
        if (vol.dimX == 0 || vol.dimY == 0 || vol.dimZ == 0 || !(vol.spacing > 0.0f) ||
            !std::isfinite(vol.spacing))
            return false;
        if (vol.dimX > kPlacementConMaxCells / vol.dimY)
            return false;
        const uint64_t xy = uint64_t(vol.dimX) * vol.dimY;
        return vol.dimZ <= kPlacementConMaxCells / xy;
    }
    // Pure-CPU con params fill (headless-testable). The tile rides along:
    // the kernels RECOMPUTE StableIDs from (seed, node, tile, customB) —
    // a zeroed tile hashes the WRONG IDs and elects wrong cell winners
    // (caught on device by PlacementGpuTests' elect-mask parity).
    static bool FillConParams(const PlacementSystem::LayerBinding& layer,
                              TileID tile,
                              const ConstraintVolume& vol,
                              PlacementConParams& out) {
        if (!VolumeFitsGpu(vol))
            return false;
        out = PlacementConParams{};
        out.origin = vol.origin;
        out.spacing = vol.spacing;
        out.dimX = vol.dimX;
        out.dimY = vol.dimY;
        out.dimZ = vol.dimZ;
        out.seedLo = (uint32_t)(layer.program.graphSeed & 0xFFFFFFFFull);
        out.seedHi = (uint32_t)(layer.program.graphSeed >> 32);
        out.nodeId = layer.program.nodeId;
        out.tileX = tile.x;
        out.tileY = tile.y;
        out.tileZ = tile.z;
        return true;
    }
    static bool BuildConPush(uint64_t instancesBDA,
                             uint64_t headBDA,
                             uint64_t nextBDA,
                             uint64_t flag2BDA,
                             uint64_t paramsBDA,
                             uint64_t countBDA,
                             PlacementConPush& out) {
        out = PlacementConPush{};
        out.instances = instancesBDA;
        out.head = headBDA;
        out.next = nextBDA;
        out.flag2 = flag2BDA;
        out.params = paramsBDA;
        out.countBuf = countBDA;
        return true;
    }
};

// ---------------------------------------------------------------------------
// PR05b: the WORLD PLACEMENT RUNTIME — one placement layer's full frame
// integration over world tiles, embeddable by the renderer (the object
// the WorldRenderer hosts per layer). Owns the whole GPU stack built by
// PR01-PR04 and drives the plan's tile lifecycle per frame:
//
//   BeginFrame(interests, deps):
//     the CPU residency tick (PlacementSystem::UpdateResidency — the
//     activation tokens + half-open interest math), then per
//     activation: claim a GPU slot (PlacementGpuTiles — stale tenants
//     evict through the rendergraph's deferred retirement), harvest
//     the world tile (BuildWorldTileDomain — heights + halo + the
//     painted mask), upload the window data + the program SSA, clear
//     the append counter, and RECORD the scatter (+ the constraint
//     trio when the layer min-spaces) into the CURRENT frame's graph.
//     Published-since-last-frame tiles finish their slot claims (the
//     chain that reads them is ordered by the graph's buffer edges).
//
//   RecordCullChain(view): the PR03 chain per published tile — the
//     per-(slot, view) visible sets + the GPU-written indirect
//     commands. The renderer then records one DrawIndexedIndirect per
//     (tile, proto) from VisSet(slot).Indirect* — everything between
//     the scatter and the draw is GPU-side, no per-instance CPU work,
//     no count readback.
// ---------------------------------------------------------------------------
struct PlacementRaster {
    smvk::ShaderProgram& indexed;
    smvk::DepthSettings depth;
    smvk::StencilSettings stencil;
    smvk::BlendSettings blend;
    smvk::MSAASettings msaa;
    smvk::RasterSettings raster;

    void Bind(smvk::CommandBuffer& cmd,
              const PlacementDrawPrograms* mesh = nullptr,
              bool card = false) const {
        if (!mesh) {
            cmd.BindRenderPipeline(indexed, tour::Static, depth, stencil, blend, msaa, raster);
            return;
        }
        const auto& pair = card ? mesh->cards : mesh->solids;
        smvk::ShaderProgram program;
        program.shaders[0] = {
            .module = pair.task, .entryPoint = "mainAS", .stage = smvk::ShaderStage::Task};
        program.shaders[1] = {
            .module = pair.mesh, .entryPoint = "mainMS", .stage = smvk::ShaderStage::Mesh};
        program.shaderCount = 2;
        if (indexed.shaderCount == 2)
            program.shaders[program.shaderCount++] =
                card ? indexed.shaders[1] : mesh->SolidFragment(indexed.shaders[1]);
        cmd.BindRenderPipeline(program, tour::Empty, depth, stencil, blend, msaa, raster);
    }
};

struct PlacementWorldRuntime {
    bool canopy = false;
    bool fullCanopy = false;
    bool batchCanopy = false;
    // Allocation capabilities are fixed at creation. PrepareMesh picks
    // this flight's path without invalidating previously recorded work.
    bool requestMesh = false;
    bool requestCardMesh = false;
    bool MeshCards() const {
        return meshPrograms && meshTable.cardCount;
    }
    // A batched layer can still fall back to packed indexed commands
    // mid-flight when a prototype loses its meshlet registration.
    bool UsesMeshDraws() const {
        return meshPrograms && Batched();
    }
    bool Batched() const {
        return batchCanopy || (!canopy && requestMesh);
    }
    uint32_t SolidBins() const {
        return CanopyLodFlag() ? protoTableCount / 3u * 2u : protoTableCount;
    }
    uint32_t VisibleStride() const {
        return pass.desc.maxInstancesPerTile * (CanopyLodFlag() ? 2u : 1u);
    }
    bool meshReported = false;
    uint32_t diagnosticLayer = 0;
    std::array<PlacementMeshSource, kPlacementCrownBins> meshSources{};
    std::array<PlacementMeshSource, kPlacementCardBins> cardSources{};
    PlacementMeshTable meshTable{};
    const PlacementDrawPrograms* meshPrograms = nullptr;
    std::array<smvk::LogicalBufferHandle, 3> meshInputs{};

    // The global tables may change on a streaming publish. Resolve at
    // most 16 solid and 8 card windows before building either visibility list.
    void PrepareMesh(smvk::ResourceManager& ctx,
                     const StaticGeometry& gfx,
                     PlacementDrawPrograms& programs,
                     uint64_t positions,
                     uint64_t shading,
                     bool enableMesh,
                     bool enableCardMesh) {
        meshPrograms = nullptr;
        meshTable.cardCount = 0;
        if (!enableMesh || !requestMesh || !Batched() || !positions || !shading ||
            uint64_t(slotBudget) * SolidBins() > smvk::CountedMeshIndirectLimit() ||
            !gfx.indexedRangesResident || gfx.clusterLogical.empty() ||
            gfx.meshletVertexLogical.empty() || gfx.meshletTriangleLogical.empty() ||
            !programs.EnsureMesh(ctx))
            return;
        auto& table = meshTable;
        table.positions = positions;
        table.shading = shading;
        table.clusters = ctx.GetBufferDeviceAddress(gfx.clusterBuffer);
        table.vertices = ctx.GetBufferDeviceAddress(gfx.meshletVertexBuffer);
        table.triangles = ctx.GetBufferDeviceAddress(gfx.meshletTriangleBuffer);
        const uint32_t solid = SolidBins();
        if (!table.clusters || !table.vertices || !table.triangles || !solid ||
            solid > kPlacementCrownBins || solid > protoSeedCache.size())
            return;
        for (uint32_t i = 0; i < solid; ++i)
            if (!ResolvePlacementMeshRange(gfx,
                                           meshSources[i],
                                           protoSeedCache[i],
                                           canopy ? seasonal[i] : glm::uvec4{},
                                           smvk::GetMeshShaderLimits(),
                                           pass.desc.maxInstancesPerTile,
                                           table.ranges[i]))
                return;
        meshInputs = {gfx.clusterLogical, gfx.meshletVertexLogical, gfx.meshletTriangleLogical};
        meshPrograms = &programs;
        if (!enableCardMesh || !requestCardMesh || !CanopyLodFlag() ||
            protoTableCount > protoSeedCache.size())
            return;
        const uint32_t cards = protoTableCount - solid;
        if (!cards || cards > kPlacementCardBins || cards * 2u != solid)
            return;
        for (uint32_t i = 0; i < cards; ++i)
            if (!ResolvePlacementCardCluster(gfx,
                                             cardSources[i],
                                             protoSeedCache[solid + i],
                                             smvk::GetMeshShaderLimits(),
                                             pass.desc.maxInstancesPerTile,
                                             table.cardClusters[i]))
                return;
        if (programs.EnsureCardMesh(ctx))
            table.cardCount = cards;
    }

    float minHeightPixels = 0.f;
    glm::vec2 prototypeY[8]{}; // actual high-detail mesh range, without culling margins
    std::vector<glm::vec4> canopyTiles;
    glm::vec2 canopyEye{}, coverageCell{};
    DependencyVersions canopyRevision{};
    bool coverageReady = false;
    // Set before Create. Changing a benchmark arm requires a fresh runtime.
    PlacementFieldMode fieldMode = PlacementFieldMode::Baseline;
    PlacementFieldBudget fieldBudget{};
    bool capacityRefused = false;
    // Recorded dispatches, reported once at shutdown for benchmark audit.
    uint64_t fieldDispatches = 0, fieldFallbacks = 0;
    uint32_t fieldFlagsSeen = 0;
    uint32_t octahedralMaterial = UINT32_MAX;
    // The canopy already has complementary pixel coverage for LODs and
    // a separate projected-height cutoff. Keep both policies independent.
    // Upper 16 bits of the shared culling flags carry a metre limit.
    uint32_t viewLimit = 0;
    uint32_t DistanceFadeFlag() const {
        return (canopy ? 0u : kPlacementCullDistanceFade) | (std::min(viewLimit, 65535u) << 16);
    }
    uint32_t CanopyLodFlag() const {
        return canopy && octahedralMaterial != UINT32_MAX ? kPlacementCullCanopyLods : 0u;
    }
    bool stampCrowns = false;
    float crownTops[8]{};
    // Optional index ranges, registered with the canopy prototypes.
    glm::uvec4 seasonal[kPlacementCrownBins]{};
    // 144 KiB per resident tile, written in the normal scatter dispatch.
    // Shares slot lifetime with the corresponding instance range.
    static constexpr uint32_t CrownCells = CanopyConfig::Side * CanopyConfig::Side;
    smvk::Holder<smvk::BufferHandle> crownBuffer;
    smvk::LogicalBufferHandle crownLogical{};
    // One world-space height per source slot. Populate it before any view
    // uses this flight, including cameras that defer culling until Hi-Z.
    struct RootTile {
        uint64_t instances, count, heights;
        uint32_t low = UINT32_MAX, high = 0; // ordered Y keys from the root shader
    };
    static_assert(sizeof(RootTile) == 32 && offsetof(RootTile, heights) == 16 &&
                  offsetof(RootTile, low) == 24);
    struct GroundBinding {
        smvk::Holder<smvk::BufferHandle> table, heights;
        smvk::LogicalBufferHandle tableL{}, heightsL{};
        std::vector<RootTile> tiles;
        uint64_t address = 0;
        uint64_t contacts = 0;
        float snowLine = -1.f, contactReach = 0.f;
        glm::vec2 contactEye{};
    };
    std::vector<GroundBinding> ground;
    smvk::Holder<smvk::ShaderModuleHandle> groundModule;
    smvk::ShaderProgram groundProgram{};

    // A single extra row of the existing root dispatch samples a small
    // regular grid under the camera. The distant trees retain four bytes
    // per site. RootContacts in placement_roots.cs.hlsl mirrors this tail.
    static constexpr uint32_t ContactSide = 96;
    static constexpr uint32_t CoverSide = ContactSide / 6;
    static constexpr uint32_t ContactBytes =
        16 + sizeof(float) * (ContactSide * ContactSide + CoverSide * CoverSide);
    struct RootPush {
        uint64_t tiles, surface, contacts, tracks;
        glm::vec2 eye;
        float water;
        uint32_t powder;
    };
    static_assert(sizeof(RootPush) == 48 && offsetof(RootPush, contacts) == 16 &&
                  offsetof(RootPush, eye) == 32 && offsetof(RootPush, powder) == 44);
    struct RootFrame {
        smvk::ShaderProgram* program;
        RootPush push;
        uint32_t groups, tiles;
    };
    static void RecordRoots(smvk::CommandBuffer& cmd,
                            const smvk::FrameContext& fc,
                            const smvk::PassData& pd) {
        const auto& f = fc.rg->FrameData().Get<RootFrame>(pd.frameSlot);
        cmd.BindComputePipeline(*f.program);
        cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::All);
        cmd.Dispatch(f.groups, f.tiles, 1);
    }
    uint64_t RootAddress(uint32_t flight, size_t slot) const {
        const auto base = ground[flight].address;
        return base ? base + slot * pass.desc.maxInstancesPerTile * sizeof(float) : 0;
    }
    // Large camera cuts can replace an entire cohort in one frame. Only
    // immutable CPU terrain reads run on workers. Slot retirement, uploads,
    // command recording and publication remain serialized in request order.
    std::unique_ptr<smvk::ThreadPool> harvestWorkers;
    bool triedWorkers = false;
    uint32_t harvestStride = 1;
    uint32_t maskChannel = UINT32_MAX; // single input maps to graph plane 0
    uint32_t HarvestChannels() const {
        return !masks ? 0u : (maskChannel == UINT32_MAX ? 4u : 1u);
    }
    // ---- inputs (caller-owned, must outlive the runtime) ----
    const PlacementSystem::LayerBinding* layer = nullptr; // program+protos+config
    const smvk::terrain::TerrainHField* hfield = nullptr; // the world heights
    const WorldMaskGrid* masks = nullptr;                 // the world paint
    float tileSize = 64.0f;
    float haloMeters = 2.0f; // WorldTileHaloMeters(minSpacing, texel)
    // A stroke changes a source window, not the placement program. The
    // dependency version remains the full-source replacement mechanism.
    // Invert the halo and global stride snap used by BuildWorldTileDomain.
    void InvalidateSourceWindow(glm::vec2 lo, glm::vec2 hi, float pitch) {
        if (!layer || !(pitch > 0) || !(tileSize > 0))
            return;
        const float stride = float(std::max(1u, harvestStride));
        const float pad = (std::max(std::ceil(haloMeters / pitch), stride) + stride) * pitch;
        system.InvalidateRegion(layer->programId, tileSize, lo, hi, pad);
    }

    void InvalidateMaskTiles(std::span<const uint32_t> changed) {
        if (changed.empty() || !layer || !hfield || !masks || !masks->tileRes ||
            !masks->tilesPerAxis || (!canopy && !ProgramUsesEcotopeMask(layer->program)))
            return;
        const auto& meta = hfield->meta;
        const auto n = masks->tilesPerAxis;
        const float pitch = meta.gBlock / float(masks->tileRes);
        for (auto tile : changed) {
            if (tile / n >= n)
                continue;
            const auto lo =
                glm::vec2(meta.originX, meta.originZ) + glm::vec2(tile % n, tile / n) * meta.gBlock;
            InvalidateSourceWindow(lo, lo + meta.gBlock, pitch);
        }
        // Density may create or erase an entire tile, even outside the
        // previous canopy list. Heights cannot change that list.
        if (fullCanopy)
            coverageReady = false;
    }

    uint32_t slotBudget = 8; // concurrent resident GPU tiles
    uint32_t viewBudget = 1; // per-view visible sets per tile
    uint32_t maxInstancesPerTile = kPlacementMaxTileInstances;
    bool castDirectionalShadows = false; // opaque prototypes, set before Create
    bool reflectWater = false;           // one more compact list per flight

    // Each published tile has two auxiliary output buffers per flight.
    // The light views and optional mirror use disjoint ranges. The mask
    // and prefix bins stay in workgroup memory.
    static constexpr uint32_t kShadowCascades = 4;
    struct ShadowSet {
        smvk::Holder<smvk::BufferHandle> visible, indirect;
        smvk::LogicalBufferHandle visibleL{}, indirectL{};

        static constexpr uint64_t CommandOffset(uint32_t cascade) {
            return uint64_t(cascade) * kPlacementMaxProtos * kPlacementIndirectStride;
        }
        bool Create(smvk::ResourceManager& ctx,
                    smvk::RenderGraph& rg,
                    uint32_t capacity,
                    uint32_t viewCount) {
            visible = ctx.CreateBuffer(sizeof(uint32_t) * capacity * viewCount,
                                       smvk::BufferType_Storage,
                                       "placement shadow indices");
            indirect = ctx.CreateBuffer(
                CommandOffset(viewCount), smvk::BufferType_Indirect, "placement shadow commands");
            if (visible.empty() || indirect.empty())
                return false;
            visibleL = rg.AddExternalBuffer(visible, "placement shadow indices");
            indirectL = rg.AddExternalBuffer(indirect, "placement shadow commands");
            return !visibleL.empty() && !indirectL.empty();
        }
        void Destroy(smvk::RenderGraph& rg) {
            if (!visibleL.empty())
                rg.FreeBuffer(visibleL);
            if (!indirectL.empty())
                rg.FreeBuffer(indirectL);
        }
    };
    std::vector<ShadowSet> shadowSets; // [slot * viewBudget + flight]
    smvk::Holder<smvk::ShaderModuleHandle> shadowModule;
    smvk::ShaderProgram shadowProgram{};

    // One dispatch covers the camera, another covers its light/mirror
    // slices. Each flight owns both tables and every output they point to.
    struct ShadowTile {
        uint64_t instances, count, visible, indirect, alive, roots;
        glm::vec4 canopyBounds;     // world XZ centre, padded half-size
        glm::vec2 heightRange{};    // min/max terrain samples, including the halo
        uint64_t resolvedRange = 0; // actual root extrema for this flight
    };
    static_assert(offsetof(ShadowTile, heightRange) == 64 &&
                  offsetof(ShadowTile, resolvedRange) == 72);
    static_assert(sizeof(ShadowTile) == 80 && offsetof(ShadowTile, roots) == 40 &&
                  offsetof(ShadowTile, canopyBounds) == 48);
    struct ShadowBatch {
        smvk::Holder<smvk::BufferHandle> table;
        smvk::LogicalBufferHandle logical{};
        std::vector<ShadowTile> tiles;
        // Tail of the per-flight table. One mask per row followed by
        // (row << 6 | dense slice << 3 | view) per surviving tile/view.
        // Commands retain the original view index. Only visibility storage
        // is dense, so an absent cascade consumes no per-instance slots.
        std::vector<uint32_t> work;
        // Only used for batched canopy. Visible indices and raw commands
        // are tile-major. Packed commands are view-major with two counts.
        smvk::Holder<smvk::BufferHandle> visible, raw, packed;
        smvk::LogicalBufferHandle visibleL{}, rawL{}, packedL{};
        uint32_t visibleCapacity = 0;
        uint32_t slices = 0, viewStride = 0, verdictOffset = 0;
        uint32_t VisibleSlice(size_t row, uint32_t view) const {
            return std::popcount(work[row] & ((1u << view) - 1u));
        }
        // Called only after this flight retires and before declaring any
        // users of its external buffer. Keep the high-water allocation.
        void ReserveVisible(smvk::ResourceManager& ctx,
                            smvk::RenderGraph& rg,
                            uint32_t required,
                            uint32_t limit,
                            uint32_t stride) {
            if (required <= visibleCapacity)
                return;
            if (required > limit)
                throw std::runtime_error("placement view count exceeded tile budget");
            const auto capacity = std::min(limit, std::bit_ceil(required));
            auto next = ctx.CreateBuffer(
                sizeof(uint32_t) * stride * capacity, smvk::BufferType_Storage, "canopy indices");
            if (next.empty())
                throw std::runtime_error("placement index allocation failed");
            const auto handle = rg.AddExternalBuffer(next, "canopy indices");
            if (handle.empty())
                throw std::runtime_error("placement index registration failed");
            if (!visibleL.empty())
                rg.FreeBuffer(visibleL);
            visibleL = handle;
            visible = std::move(next);
            visibleCapacity = capacity;
        }
        uint64_t diagnosticFrame = 0;
        uint32_t recordedViews = 0;
        uint64_t meshAddress = 0;
        smvk::LogicalBufferHandle meshHz{};
        std::array<PlacementMeshRange, kPlacementCrownBins> diagnosticRanges{};
        std::array<uint32_t, kPlacementCrownBins> diagnosticFullTriangles{};
        uint32_t diagnosticCardCount = 0;
        std::array<uint32_t, kPlacementCardBins> diagnosticCards{};
        static uint32_t CardTaskOffset(uint32_t capacity) {
            return TaskOffset(capacity) +
                   kPlacementCrownBins * capacity * sizeof(PlacementTaskCommand);
        }
        static uint32_t TaskOffset(uint32_t capacity) {
            return 16u + BatchBins * kPlacementIndirectStride * capacity;
        }
        void Destroy(smvk::RenderGraph& rg) {
            for (auto handle : {logical, visibleL, rawL, packedL})
                if (!handle.empty())
                    rg.FreeBuffer(handle);
        }
    };
    // Eight species with three LOD bins each. See placement_batch.hlsli
    // and placement_pack.cs.hlsl for the corresponding shader limits.
    static constexpr uint32_t BatchBins = 24, BatchRows = 512;
    using ReceiverHull = tour::gpu_scene::HierarchyReceiverHull;
    static_assert(sizeof(ReceiverHull) == 208 && offsetof(ReceiverHull, count) == 192);
    static_assert(kPlacementIndirectStride == 20 && kPlacementMaxTileInstances <= 65536);
    std::vector<ShadowBatch> cameraBatches;
    smvk::Holder<smvk::ShaderModuleHandle> packModule;
    smvk::ShaderProgram packProgram{};

    bool CreateBatches(smvk::ResourceManager& ctx,
                       smvk::RenderGraph& rg,
                       std::vector<ShadowBatch>& batches,
                       uint32_t slices) {
        batches.resize(viewBudget);
        for (auto& b : batches) {
            b.tiles.reserve(slotBudget);
            b.table = ctx.CreateBuffer(
                sizeof(ShadowTile) * slotBudget +
                    (Batched() ? (BatchRows + slotBudget * slices + 3u) * sizeof(uint32_t) +
                                     slices * sizeof(ReceiverHull) +
                                     (requestMesh ? sizeof(PlacementMeshTable) : 0u)
                               : 0),
                smvk::BufferType_Uniform,
                "placement tile table");
            if (b.table.empty())
                return false;
            b.logical = rg.AddExternalBuffer(b.table, "placement tile table");
            if (b.logical.empty())
                return false;
            if (!Batched())
                continue;
            b.slices = slices;
            b.viewStride = ShadowBatch::TaskOffset(slotBudget);
            if (requestMesh)
                b.viewStride = ShadowBatch::CardTaskOffset(slotBudget);
            if (requestMesh && requestCardMesh)
                b.viewStride += kPlacementCardBins * slotBudget * sizeof(PlacementTaskCommand);
            b.verdictOffset = sizeof(PlacementIndirectCmd) * BatchBins * slotBudget * slices;
            b.raw = ctx.CreateBuffer(b.verdictOffset + sizeof(glm::uvec4) * BatchRows * slices,
                                     smvk::BufferType_Storage,
                                     "canopy bins");
            b.packed =
                ctx.CreateBuffer(b.viewStride * slices, smvk::BufferType_Indirect, "canopy draws");
            if (b.raw.empty() || b.packed.empty())
                return false;
            b.rawL = rg.AddExternalBuffer(b.raw, "canopy bins");
            b.packedL = rg.AddExternalBuffer(b.packed, "canopy draws");
            if (b.rawL.empty() || b.packedL.empty())
                return false;
        }
        return true;
    }
    struct PackPush {
        uint64_t tiles, outputBase;
        uint32_t rows, bins, viewStride, capacity;
        uint64_t geometry;
        uint32_t solidBins, reserved;
    };
    static_assert(sizeof(PackPush) == 48 && offsetof(PackPush, rows) == 16 &&
                  offsetof(PackPush, solidBins) == 40);
    struct PackFrame {
        smvk::ShaderProgram* program;
        PackPush push;
        uint32_t views;
    };
    static void RecordPack(smvk::CommandBuffer& cmd,
                           const smvk::FrameContext& fc,
                           const smvk::PassData& pd) {
        const auto& f = fc.rg->FrameData().Get<PackFrame>(pd.frameSlot);
        cmd.BindComputePipeline(*f.program);
        cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::All);
        cmd.Dispatch(f.push.solidBins == f.push.bins ? 1u : 2u, f.views, 1);
    }
    std::vector<ShadowBatch> shadowBatches;
    struct ShadowPush {
        uint64_t tiles, renderViews, protoTable;
        glm::vec3 camPos;
        uint32_t protoCount;
        uint32_t viewBase, cascadeCount, mirrorView, flags;
        float snowLine, contactReach;
        glm::vec2 contactEye;
        uint64_t hiz;
        uint32_t hizInfo;
        float padding;
        uint64_t verdicts;
        glm::vec2 prototypeY[8];
        float minHeightPixels;
        uint32_t rows;
        glm::vec2 mirrorXZ;
        float mirrorY;
        uint32_t receiverOffset;
    };
    static_assert(offsetof(ShadowPush, receiverOffset) == 180);
    static_assert(offsetof(ShadowPush, mirrorXZ) == 168);
    static_assert(offsetof(ShadowPush, rows) == 164);
    static_assert(offsetof(ShadowPush, prototypeY) == 96 &&
                  offsetof(ShadowPush, minHeightPixels) == 160);
    static_assert(offsetof(ShadowPush, padding) == 84 && offsetof(ShadowPush, verdicts) == 88);
    static_assert(offsetof(ShadowPush, snowLine) == 56 && offsetof(ShadowPush, contactEye) == 64);
    static_assert(sizeof(ShadowPush) == 184 && offsetof(ShadowPush, hiz) == 72 &&
                  offsetof(ShadowPush, camPos) == 24 && offsetof(ShadowPush, protoCount) == 36 &&
                  offsetof(ShadowPush, viewBase) == 40 && offsetof(ShadowPush, flags) == 52);
    struct ShadowFrame {
        smvk::ShaderProgram* program;
        ShadowPush push;
        uint32_t tileCount, viewCount;
    };
    static void RecordShadowCull(smvk::CommandBuffer& cmd,
                                 const smvk::FrameContext& fc,
                                 const smvk::PassData& pd) {
        const auto& f = fc.rg->FrameData().Get<ShadowFrame>(pd.frameSlot);
        cmd.BindComputePipeline(*f.program);
        cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::All);
        cmd.Dispatch(f.tileCount, f.viewCount, 1);
    }

    // ---- the owned stack ----
    PlacementSystem system; // the CPU tile map + the tokens
    PlacementPass pass;     // the per-slot instance buffers + counters
    PlacementScatterPrograms scatter;
    PlacementCullPrograms cullPrograms;
    PlacementConstraint constraint;
    PlacementProgramGpu program;          // the uploaded graph SSA
    PlacementGpuTiles slots;              // TileKey -> pass-slot map + tokens
    std::vector<PlacementVisibleSet> vis; // [slot * viewBudget + view]
    // The prototype table (bounds + species distance + index range per
    // proto), a READ-ONLY BDA buffer uploaded by SeedIndirect once per
    // mesh-table change. RecordCullChain passes its BDA into the cull and
    // draw-build pushes (the metadata no longer rides the 256-byte push, so
    // the prototype count is bounded by the table buffer, not the push).
    smvk::Holder<smvk::BufferHandle> protoTableBuffer;
    smvk::LogicalBufferHandle protoTableLogical{};
    uint32_t protoTableCount = 0;
    float canopyPadding = 0.f;
    // The seed cache: SeedIndirect is called EVERY frame (the per-frame
    // publication commit) but must only re-upload when the mesh table
    // actually changed — an unchanged seed set is a no-op return. The
    // prototype count is tracked separately so a layer prototype-list
    // edit (same seed commands, different bounds/distance) re-uploads too.
    std::vector<PlacementIndirectCmd> protoSeedCache;
    glm::uvec4 seasonalCache[kPlacementCrownBins]{};
    uint32_t protoSeedProtoCount = 0;
    // The program revision (the hashed graph inputs + deps) — a change
    // re-uploads the GPU SSA so an editor graph edit reaches the tiles
    // regenerating under it (the review's finding: the once-at-Create
    // upload served stale instructions).
    uint64_t programRevision = 0;
    bool created = false;

    // ---- static record ABI (per-flight slots, non-capturing record fns) ----
    struct ScatterEvalFrame {
        smvk::ShaderProgram* program = nullptr;
        PlacementScatterPush push{};
    };
    static void RecordScatterEval(smvk::CommandBuffer& cmd,
                                  const smvk::FrameContext& fc,
                                  const smvk::PassData& pd) {
        const ScatterEvalFrame& f = fc.rg->FrameData().Get<ScatterEvalFrame>(pd.frameSlot);
        PlacementScatterPrograms::PushAndDispatchScatter(cmd, *f.program, f.push);
    }
    struct ConstraintFrame {
        smvk::ShaderProgram* program = nullptr;
        PlacementConPush push{};
        uint32_t width = 0;
    };
    static void RecordConstraint(smvk::CommandBuffer& cmd,
                                 const smvk::FrameContext& fc,
                                 const smvk::PassData& pd) {
        const ConstraintFrame& f = fc.rg->FrameData().Get<ConstraintFrame>(pd.frameSlot);
        PlacementConstraint::PushAndDispatchCon(cmd, *f.program, f.push, f.width);
    }
    struct CullFrame {
        smvk::ShaderProgram* program = nullptr;
        PlacementCullPush push{};
        uint32_t groups = 0;
    };
    static void RecordCull(smvk::CommandBuffer& cmd,
                           const smvk::FrameContext& fc,
                           const smvk::PassData& pd) {
        const CullFrame& f = fc.rg->FrameData().Get<CullFrame>(pd.frameSlot);
        PlacementCullPrograms::PushAndDispatchCull(cmd, *f.program, f.push, f.groups);
    }
    struct PrefixFrame {
        smvk::ShaderProgram* program = nullptr;
        PlacementCullPush push{};
    };
    static void RecordPrefix(smvk::CommandBuffer& cmd,
                             const smvk::FrameContext& fc,
                             const smvk::PassData& pd) {
        const PrefixFrame& f = fc.rg->FrameData().Get<PrefixFrame>(pd.frameSlot);
        PlacementCullPrograms::PushAndDispatchPrefix(cmd, *f.program, f.push);
    }
    struct ScatterVisFrame {
        smvk::ShaderProgram* program = nullptr;
        PlacementScatterVisPush push{};
        uint32_t groups = 0;
    };
    static void RecordScatterVis(smvk::CommandBuffer& cmd,
                                 const smvk::FrameContext& fc,
                                 const smvk::PassData& pd) {
        const ScatterVisFrame& f = fc.rg->FrameData().Get<ScatterVisFrame>(pd.frameSlot);
        PlacementCullPrograms::PushAndDispatchScatterVis(cmd, *f.program, f.push, f.groups);
    }
    struct DrawBuildFrame {
        smvk::ShaderProgram* program = nullptr;
        PlacementDrawBuildPush push{};
    };
    static void RecordDrawBuild(smvk::CommandBuffer& cmd,
                                const smvk::FrameContext& fc,
                                const smvk::PassData& pd) {
        const DrawBuildFrame& f = fc.rg->FrameData().Get<DrawBuildFrame>(pd.frameSlot);
        PlacementCullPrograms::PushAndDispatchDrawBuild(cmd, *f.program, f.push);
    }

    // Per-slot harvest + uploads (live while the slot is tenanted; the
    // Holders' deferred destroy retires an evicted tenant's buffers
    // behind the frames still reading them).
    // Persist the raster with its tile so other procedural consumers can
    // reuse the same world-space falloff until eviction or a path edit.
    struct SplineField {
        smvk::Holder<smvk::ImageHandle> image;
        smvk::Holder<smvk::ImageViewHandle> view;
        smvk::Holder<smvk::BindlessImageHandle> binding;
        smvk::LogicalImageViewHandle logical{};
        uint32_t index = 0;

        bool Create(smvk::ResourceManager& ctx, smvk::RenderGraph& rg) {
            smvk::ImageCreateInfo ci{};
            ci.extent = {PlacementSpline::Resolution, PlacementSpline::Resolution, 1};
            ci.format = smvk::Format::R32_Float;
            ci.usage = smvk::ImageUsage::Storage | smvk::ImageUsage::Sampled;
            ci.mipLevels = ci.arrayLayers = 1;
            ci.name = "placement spline field";
            image = ctx.CreateImage(ci, nullptr);
            if (image.empty())
                return false;
            smvk::ImageViewCreateInfo vi{};
            vi.viewType = smvk::ImageViewType::View2D;
            vi.format = smvk::Format::Undefined;
            vi.subresourceRange = {smvk::ImageAspect::Color, 0, 1, 0, 1};
            vi.name = ci.name;
            view = ctx.CreateImageView(image, vi);
            if (view.empty())
                return false;
            binding = ctx.CreateBindlessImage(view, smvk::ImageLayout::General);
            if (binding.empty())
                return false;
            index = ctx.GetBindlessIndex(binding);
            logical = rg.AddExternalImageView(view, ci.format, ci.name);
            return !logical.empty();
        }
        void Destroy(smvk::RenderGraph& rg) {
            if (!logical.empty())
                rg.FreeImageView(logical);
            logical = {};
            binding = {};
            view = {};
            image = {};
        }
        void Hint(smvk::RenderPass& rp, bool write) const {
            smvk::ImageSyncRequest use{};
            use.barrierMasks.accessMask =
                write ? smvk::AccessFlags::ShaderWrite : smvk::AccessFlags::ShaderRead;
            use.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            use.layout = smvk::ImageLayout::General;
            rp.AddImageHint(logical, use);
        }
        void Rasterize(smvk::RenderGraph& rg,
                       smvk::ShaderProgram& program,
                       smvk::LogicalBufferHandle params,
                       PlacementScatterPush& push) const {
            auto& rp = rg.AddComputePass("PlacementSplineRaster");
            smvk::BufferSyncRequest read{};
            read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
            read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            rp.AddBufferHint(params, read);
            Hint(rp, true);
            push.fieldImage = index;
            push.fieldSize = PlacementSpline::Resolution;
            auto& f = rg.PassFrameData<ScatterEvalFrame>(rp);
            f.program = &program;
            f.push = push;
            f.push.flags |= 1u;
            f.push.candidateCount = push.fieldSize * push.fieldSize;
            rp.SetRecordFn(&RecordScatterEval);
        }
    };
    struct ActiveTile {
        SplineField field;
        TileKey key{};
        uint64_t generation = 0;
        int32_t slot = -1;
        bool published = false; // scatter recorded; drawable
        WorldTileData data;     // the harvested window (CPU side)
        glm::vec2 heightRange{};
        uint32_t viewMask = UINT32_MAX; // bit 0 camera, then cascades and mirror
        uint32_t rootRow = 0;
        PlacementHeightfieldGpu hf; // the uploaded heights
        PlacementEcoMaskGpu eco;    // the uploaded paint
        PlacementParamsGpu params;  // the scatter params
        // The PER-TILE constraint ALIVE flags (flag2[slot].y — the kill
        // pass's min-spacing verdict). PER-TILE because the cull chain
        // reads it every frame until eviction, long after the shared
        // constraint scratch (head/next/params) has moved on to a later
        // tile's generation — a shared flag2 would serve the LAST tile's
        // verdicts to every resident tile (the review's findings 5+7).
        // Created at tenancy only when the layer min-spaces; empty =
        // no constraint filter (the cull's alive test off).
        smvk::Holder<smvk::BufferHandle> aliveBuffer;
        smvk::LogicalBufferHandle aliveL{};
        uint64_t aliveBDA = 0;
        void Destroy(smvk::RenderGraph& rg) {
            field.Destroy(rg);
            hf.Destroy(rg);
            eco.Destroy(rg);
            params.Destroy(rg);
            if (!aliveL.empty())
                rg.FreeBuffer(aliveL);
            aliveL = {};
            aliveBuffer = {};
            aliveBDA = 0;
            data = WorldTileData{};
            key = TileKey{};
            generation = 0;
            slot = -1;
            published = false;
        }
    };
    std::vector<ActiveTile> active; // slot-indexed

    bool FindCanopyAnchor(glm::vec3 eye,
                          uint32_t speciesMask,
                          uint32_t standMin,
                          uint32_t standMax,
                          float minGroundY,
                          glm::vec3& anchor) const {
        if (!canopy || !layer)
            return false;
        CanopyAnchor query{eye, speciesMask, standMin, standMax, minGroundY};
        bool found = false;
        for (const auto& tile : active)
            if (tile.published)
                found |=
                    query.Consider(tile.data, tile.key.tile, uint32_t(layer->prototypes.size()));
        if (found)
            anchor = query.ground;
        return found;
    }

    [[nodiscard]] bool Valid() const {
        return created && pass.Valid();
    }

    bool Create(smvk::ResourceManager& ctx, smvk::RenderGraph& rg) {
        if (!layer || !hfield || !masks)
            return false;
        if (fullCanopy && (!batchCanopy || !hfield->meta.hRes ||
                           tileSize != CanopyConfig::TileSize(hfield->meta) || maskChannel != 1 ||
                           harvestStride != CanopyConfig::Stride(hfield->meta)))
            return false;
        if (slotBudget == 0 || viewBudget == 0 ||
            layer->config.candidatesPerTile > maxInstancesPerTile)
            return false;
        capacityRefused = false;
        Destroy(rg);
        PlacementPassDesc desc{};
        desc.maxInstancesPerTile = maxInstancesPerTile;
        desc.maxTiles = slotBudget;
        desc.pageTiles = Batched();
        if (!pass.Ensure(ctx, rg, desc))
            return false;
        if (!scatter.Ensure(ctx))
            return false;
        if (!layer->spline && fieldMode != PlacementFieldMode::Baseline &&
            (!canopy || fieldMode == PlacementFieldMode::Combined) &&
            !scatter.EnsureFields(ctx, canopy))
            std::fprintf(stderr, "[Placement] field shader unavailable, using baseline\n");
        if (!cullPrograms.Ensure(ctx))
            return false;
        // The COMPLETE constraint object — buffers, not just the shader
        // programs (the review's CRITICAL finding: EnsureShaders alone
        // left UploadParams/Clear asserting against unallocated handles
        // the moment a layer min-spaces). Sized by the pass's tile
        // capacity; the scratch is shared and the trio is PACED one tile
        // per frame (see BeginFrame).
        if (!constraint.Create(ctx, rg, desc.maxInstancesPerTile, kPlacementConMaxCells))
            return false;
        // Validate against the planes actually harvested from world paint.
        if (!program.Upload(ctx, rg, layer->program, layer->programId, 0, HarvestChannels()))
            return false;
        ground.resize(viewBudget);
        if (canopy) {
            try {
                groundModule = ctx.CreateShaderModule(
                    readFile("content/shaders/placement_roots.cs.hlsl.spv"), "placementRootsCS");
            } catch (...) {
                return false;
            }
            if (groundModule.empty())
                return false;
            smvk::Shader cs{.module = groundModule,
                            .entryPoint = "mainCS",
                            .stage = smvk::ShaderStage::Compute};
            groundProgram = {.shaders = {cs}, .shaderCount = 1};
            for (auto& f : ground) {
                f.tiles.reserve(slotBudget);
                f.table = ctx.CreateBuffer(sizeof(RootTile) * slotBudget,
                                           smvk::BufferType_Storage,
                                           "placement root tiles");
                f.heights = ctx.CreateBuffer(sizeof(float) * slotBudget * desc.maxInstancesPerTile +
                                                 ContactBytes,
                                             smvk::BufferType_Storage,
                                             "placement roots");
                if (f.table.empty() || f.heights.empty())
                    return false;
                f.tableL = rg.AddExternalBuffer(f.table, "placement root tiles");
                f.heightsL = rg.AddExternalBuffer(f.heights, "placement roots");
                if (f.tableL.empty() || f.heightsL.empty())
                    return false;
            }
        }
        coverageReady = false;
        slots.Init(slotBudget);
        if (Batched()) {
            if ((canopy && !CanopyLodFlag()) || slotBudget > BatchRows ||
                !CreateBatches(ctx, rg, cameraBatches, 1))
                return false;
        } else {
            vis.resize(size_t(slotBudget) * size_t(viewBudget));
        }
        for (auto& v : vis)
            if (!v.Create(ctx, rg, desc.maxInstancesPerTile, CanopyLodFlag() != 0))
                return false;
        if (Batched() || castDirectionalShadows || reflectWater) {
            try {
                if (Batched()) {
                    packModule = ctx.CreateShaderModule(
                        readFile("content/shaders/placement_pack.cs.hlsl.spv"), "placementPackCS");
                    if (packModule.empty())
                        return false;
                    smvk::Shader pack{.module = packModule,
                                      .entryPoint = "mainCS",
                                      .stage = smvk::ShaderStage::Compute};
                    packProgram = {.shaders = {pack}, .shaderCount = 1};
                }
                shadowModule = ctx.CreateShaderModule(
                    readFile(Batched() ? "content/shaders/placement_shadow.cs.hlsl.batch.spv"
                                       : "content/shaders/placement_shadow.cs.hlsl.spv"),
                    "placementShadowCS");
            } catch (...) {
                return false;
            }
            if (shadowModule.empty())
                return false;
            smvk::Shader cs{.module = shadowModule,
                            .entryPoint = "mainCS",
                            .stage = smvk::ShaderStage::Compute};
            shadowProgram = {.shaders = {cs}, .shaderCount = 1};
            const uint32_t count =
                (castDirectionalShadows ? kShadowCascades : 0u) + (reflectWater ? 1u : 0u);
            if (count && !CreateBatches(ctx, rg, shadowBatches, count))
                return false;
            if (count && !Batched())
                shadowSets.resize(vis.size());
            for (auto& set : shadowSets)
                if (!set.Create(
                        ctx, rg, desc.maxInstancesPerTile * (CanopyLodFlag() ? 2 : 1), count))
                    return false;
        }
        if (canopy && stampCrowns && slotBudget <= 65535 && !layer->spline &&
            layer->config.minSpacing <= 0 && layer->config.candidatesPerTile == CrownCells &&
            maxInstancesPerTile >= CrownCells && layer->prototypes.size() <= 8) {
            crownBuffer = ctx.CreateBuffer(uint64_t(slotBudget) * CrownCells * sizeof(float),
                                           smvk::BufferType_Storage,
                                           "canopy heights");
            if (!crownBuffer.empty())
                crownLogical = rg.AddExternalBuffer(crownBuffer, "canopy heights");
        }
        active.resize(slotBudget); // default-constructed in place (the
                                   // Holders' copies are deleted)
        // The layer (the caller keeps it alive) registered on the CPU
        // system under its own id.
        if (!system.hasLayer(layer->programId))
            system.registerLayer(*layer);
        created = true;
        return true;
    }
    void Destroy(smvk::RenderGraph& rg) {
        if (fieldDispatches || fieldFallbacks)
            std::fprintf(stderr,
                         "[PlacementFields] dispatched=%llu fallback=%llu flags=0x%x canopy=%u\n",
                         static_cast<unsigned long long>(fieldDispatches),
                         static_cast<unsigned long long>(fieldFallbacks),
                         fieldFlagsSeen,
                         unsigned(scatter.fieldsCanopy));
        fieldDispatches = fieldFallbacks = 0;
        fieldFlagsSeen = 0;
        for (auto& a : active) {
            if (a.published)
                system.ForgetTile(a.key);
            a.Destroy(rg);
        }
        active.clear();
        if (!crownLogical.empty())
            rg.FreeBuffer(crownLogical);
        crownLogical = {};
        crownBuffer = {};
        for (auto& v : vis)
            v.Destroy(rg);
        vis.clear();
        for (auto& set : shadowSets)
            set.Destroy(rg);
        shadowSets.clear();
        for (auto& batch : shadowBatches)
            batch.Destroy(rg);
        for (auto& batch : cameraBatches)
            batch.Destroy(rg);
        cameraBatches.clear();
        packProgram = smvk::ShaderProgram();
        packModule = {};
        for (auto& f : ground) {
            if (!f.tableL.empty())
                rg.FreeBuffer(f.tableL);
            if (!f.heightsL.empty())
                rg.FreeBuffer(f.heightsL);
        }
        ground.clear();
        groundProgram = smvk::ShaderProgram();
        groundModule = {};
        shadowBatches.clear();
        shadowProgram = smvk::ShaderProgram();
        shadowModule = {};
        program.Destroy(rg);
        constraint.Destroy(rg);
        cullPrograms.Destroy();
        scatter.Destroy();
        pass.Destroy(rg);
        // The runtime is host-owned and can outlive the Vulkan device.
        // PlacementPass keeps its module across buffer-only rebuilds.
        pass.DestroyShaders();
        if (!protoTableLogical.empty())
            rg.FreeBuffer(protoTableLogical);
        protoTableLogical = {};
        protoTableBuffer = {};
        protoTableCount = 0;
        meshPrograms = nullptr;
        meshReported = false;
        protoSeedCache.clear();
        protoSeedProtoCount = 0;
        slots.Init(0);
        created = false;
    }

    // The per-slot visible set (the draw feed): the renderer records
    // DrawIndexedIndirect(vis.Indirect*, proto * stride, 1, stride) per
    // published tile + proto.
    [[nodiscard]] const PlacementVisibleSet* VisSet(int32_t slot, uint32_t view = 0) const {
        if (slot < 0 || slot >= int32_t(active.size()) || view >= viewBudget || vis.empty() ||
            !active[size_t(slot)].published)
            return nullptr;
        return &vis[size_t(slot) * size_t(viewBudget) + size_t(view)];
    }

    // Plan before ResolveRoots. CullTiles must consume the same camera,
    // contiguous cascades and optional last mirror in this order. A slot
    // needs ground data if any one of these views can see it.
    void PlanCanopyViews(const smvk::RenderViewSet& views,
                         uint32_t camera,
                         uint32_t sun,
                         uint32_t cascades,
                         uint32_t mirror,
                         uint64_t report = 0) {
        uint32_t residents = 0, roots = 0, tasks = 0;
        const uint32_t count = 1u + cascades + uint32_t(mirror != UINT32_MAX);
        for (auto& tile : active) {
            if (!tile.published)
                continue;
            const auto& d = tile.data.domain;
            const auto half = .5f * (d.extentMax - d.extentMin);
            tile.viewMask = 0;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t v = !i ? camera : (i <= cascades ? sun + i - 1 : mirror);
                if (!(canopyPadding > 0.f) || layer->spline ||
                    CanopyColumnVisible(
                        d.extentMin + half, half + canopyPadding, views.Get(v).m_viewPlanes)) {
                    tile.viewMask |= 1u << i;
                    ++tasks;
                }
            }
            ++residents;
            roots += tile.viewMask != 0;
        }
        if (report)
            std::fprintf(stderr,
                         "[CanopyCPU] frame=%llu roots=%u/%u groups=%u/%u pages=%zu\n",
                         (unsigned long long)report,
                         roots,
                         residents,
                         tasks,
                         count * residents,
                         pass.instanceBuffers.size());
    }

    void ResolveRoots(smvk::ResourceManager& ctx,
                      smvk::RenderGraph& rg,
                      uint32_t flight,
                      smvk::LogicalBufferHandle surfaceL,
                      uint64_t surface,
                      uint64_t tracks = 0,
                      glm::vec2 eye = {},
                      float water = -3.4e38f,
                      uint32_t powder = UINT32_MAX,
                      float snowLine = -1.f) {
        if (flight >= ground.size())
            return;
        auto& f = ground[flight];
        f.address = f.contacts = 0;
        f.snowLine = -1.f;
        f.contactEye = eye;
        f.contactReach = 0.f;
        if (!surface || surfaceL.empty() || f.heights.empty())
            return;
        f.tiles.clear();
        smvk::BufferSyncRequest read{}, write{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
        read.barrierMasks.stageMask = write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        uint32_t lastPage = UINT32_MAX;
        smvk::RenderPass* roots = nullptr;
        for (uint32_t s = 0; s < active.size(); ++s) {
            if (!active[s].published || !active[s].viewMask)
                continue;
            active[s].rootRow = uint32_t(f.tiles.size());
            if (!roots) {
                roots = &rg.AddComputePass("PlacementRoots");
                roots->AddBufferHint(surfaceL, read);
                auto ranges = read;
                ranges.barrierMasks.accessMask =
                    smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
                roots->AddBufferHint(f.tableL, ranges);
                roots->AddBufferHint(f.heightsL, write);
                f.address = ctx.GetBufferDeviceAddress(f.heights);
            }
            if (s / pass.PageSize() != lastPage) {
                roots->AddBufferHint(pass.instanceLogicals[s], read);
                roots->AddBufferHint(pass.countLogicals[s], read);
                lastPage = s / pass.PageSize();
            }
            f.tiles.push_back({pass.TileInstancesAddress(ctx, s),
                               pass.TileCountAddress(ctx, s),
                               RootAddress(flight, s)});
        }
        if (!roots)
            return;
        ctx.UploadDataToBuffer(f.table,
                               f.tiles.data(),
                               f.tiles.size() * sizeof(RootTile),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite,
                               0,
                               0);
        auto& frame = rg.PassFrameData<RootFrame>(*roots);
        frame.program = &groundProgram;
        frame.groups = (pass.desc.maxInstancesPerTile + 127) / 128;
        frame.tiles = uint32_t(f.tiles.size());
        f.snowLine = snowLine;
        if (tracks && powder != UINT32_MAX) {
            // The snapped origin can shift by one sample. Include it and
            // an extra guard row for rounding at the edge of a large map.
            f.contactReach =
                hfield ? (ContactSide / 2 + 2) * hfield->meta.gBlock / 2048.f : 3.4e38f;
            f.contacts = f.address + sizeof(float) * slotBudget * pass.desc.maxInstancesPerTile;
            frame.groups = std::max(frame.groups, (ContactSide * ContactSide + 127u) / 128u);
            ++frame.tiles;
        }
        frame.push = {
            ctx.GetBufferDeviceAddress(f.table), surface, f.contacts, tracks, eye, water, powder};
        roots->SetRecordFn(&RecordRoots);
    }

    bool RecordAuxiliaryCulls(smvk::ResourceManager& ctx,
                              smvk::RenderGraph& rg,
                              uint32_t flight,
                              smvk::LogicalBufferHandle views,
                              uint64_t viewsAddress,
                              uint32_t viewBase,
                              uint32_t cascades,
                              const glm::vec3& eye,
                              uint32_t mirrorView = UINT32_MAX,
                              uint64_t diagnosticFrame = 0,
                              smvk::LogicalBufferHandle mirrorHz = {},
                              uint64_t hzAddress = 0,
                              uint32_t hzInfo = 0,
                              glm::vec3 mirrorEye = {},
                              std::span<const ReceiverHull> receivers = {}) {
        const bool mirror = mirrorView != UINT32_MAX;
        if (!created || shadowBatches.empty() || flight >= viewBudget || !protoTableCount ||
            !viewsAddress || views.empty() || (!cascades && !mirror) ||
            cascades > kShadowCascades || (cascades && !castDirectionalShadows) ||
            (mirror && !reflectWater))
            return false;
        return CullTiles(ctx,
                         rg,
                         flight,
                         views,
                         viewsAddress,
                         viewBase,
                         cascades,
                         eye,
                         mirrorView,
                         kPlacementCullFrustum | kPlacementCullDistance | DistanceFadeFlag(),
                         false,
                         diagnosticFrame,
                         mirrorHz,
                         hzAddress,
                         mirror && Batched() ? hzInfo : 0u,
                         mirrorEye,
                         receivers);
    }

    bool CullTiles(smvk::ResourceManager& ctx,
                   smvk::RenderGraph& rg,
                   uint32_t flight,
                   smvk::LogicalBufferHandle views,
                   uint64_t viewsAddress,
                   uint32_t viewBase,
                   uint32_t cascades,
                   const glm::vec3& eye,
                   uint32_t mirrorView,
                   uint32_t flags,
                   bool camera,
                   uint64_t diagnosticFrame,
                   smvk::LogicalBufferHandle hizLogical = {},
                   uint64_t hizAddress = 0,
                   uint32_t hizInfo = 0,
                   glm::vec3 mirrorEye = {},
                   std::span<const ReceiverHull> receivers = {}) {
        const bool mirror = mirrorView != UINT32_MAX;
        const bool useHiz = hizInfo && hizAddress && !hizLogical.empty();
        smvk::BufferSyncRequest read{}, write{};
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
        read.barrierMasks.stageMask = write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
        auto& batch = (camera ? cameraBatches : shadowBatches)[flight];
        // The flight has retired. Camera and auxiliary passes can be
        // scheduled in either order. Check each before reusing its table.
        if (batch.diagnosticFrame)
            CheckPackedDraws(ctx, batch, batch.diagnosticFrame, !camera);
        batch.diagnosticFrame = Batched() && diagnosticFrame % 60u == 0 ? diagnosticFrame : 0;
        batch.recordedViews = cascades + uint32_t(mirror);
        batch.tiles.clear();
        const auto viewBits = (1u << batch.recordedViews) - 1u;
        uint32_t visibleBase = 0;
        if (Batched()) {
            batch.work.resize(BatchRows);
            uint32_t required = 0;
            for (const auto& tile : active) {
                if (!tile.published)
                    continue;
                const auto mask = (tile.viewMask >> (camera ? 0u : 1u)) & viewBits;
                required += std::popcount(mask);
            }
            batch.ReserveVisible(ctx, rg, required, slotBudget * batch.slices, VisibleStride());
        }
        uint32_t lastPage = UINT32_MAX;
        smvk::RenderPass* passNode = nullptr;
        for (uint32_t s = 0; s < active.size(); ++s) {
            const auto& tile = active[s];
            if (!tile.published)
                continue;
            if (Batched()) {
                const uint32_t mask = (tile.viewMask >> (camera ? 0u : 1u)) & viewBits;
                if (!mask)
                    continue;
                const uint32_t r = uint32_t(batch.tiles.size());
                batch.work[r] = mask;
                uint32_t ordinal = 0;
                for (uint32_t v = 0; v < batch.recordedViews; ++v)
                    if (mask & (1u << v))
                        batch.work.push_back((r << 6u) | (ordinal++ << 3u) | v);
            }
            if (!passNode) {
                passNode = &rg.AddComputePass(
                    camera ? (canopy ? "CanopyCull" : "PlacementBatchCull")
                           : (Batched() ? (canopy ? "CanopyAuxCull" : "PlacementBatchAuxCull")
                                        : "PlacementShadowCull"));
                if (useHiz)
                    passNode->AddBufferHint(hizLogical, read);
                if (Batched()) {
                    passNode->AddBufferHint(batch.visibleL, write);
                    passNode->AddBufferHint(batch.rawL, write);
                }
                passNode->AddBufferHint(views, read);
                passNode->AddBufferHint(batch.logical, read);
                if (ground[flight].address) {
                    passNode->AddBufferHint(ground[flight].heightsL, read);
                    if (Batched())
                        passNode->AddBufferHint(ground[flight].tableL, read);
                }
                passNode->AddBufferHint(protoTableLogical, read);
            }
            if (s / pass.PageSize() != lastPage) {
                passNode->AddBufferHint(pass.instanceLogicals[s], read);
                passNode->AddBufferHint(pass.countLogicals[s], read);
                lastPage = s / pass.PageSize();
            }
            if (!tile.aliveL.empty())
                passNode->AddBufferHint(tile.aliveL, read);
            uint64_t indices, commands;
            if (Batched()) {
                const size_t base = batch.tiles.size() * batch.slices;
                indices = ctx.GetBufferDeviceAddress(batch.visible) +
                          size_t(visibleBase) * VisibleStride() * sizeof(uint32_t);
                visibleBase += std::popcount(batch.work[batch.tiles.size()]);
                commands = ctx.GetBufferDeviceAddress(batch.raw) +
                           base * BatchBins * sizeof(PlacementIndirectCmd);
            } else {
                const auto& out = shadowSets[s * viewBudget + flight];
                passNode->AddBufferHint(out.visibleL, write);
                passNode->AddBufferHint(out.indirectL, write);
                indices = ctx.GetBufferDeviceAddress(out.visible);
                commands = ctx.GetBufferDeviceAddress(out.indirect);
            }
            ShadowTile row{pass.TileInstancesAddress(ctx, s),
                           pass.TileCountAddress(ctx, s),
                           indices,
                           commands,
                           tile.aliveBDA,
                           RootAddress(flight, s),
                           {}};
            if (canopy && canopyPadding > 0.f && !layer->spline) {
                const auto& d = tile.data.domain;
                const auto half = .5f * (d.extentMax - d.extentMin);
                row.canopyBounds = glm::vec4(d.extentMin + half, half + canopyPadding);
                row.heightRange = tile.heightRange;
                // Root rows are the union of the two independently compacted tables.
                if (Batched() && row.roots)
                    row.resolvedRange = ctx.GetBufferDeviceAddress(ground[flight].table) +
                                        tile.rootRow * sizeof(RootTile) + offsetof(RootTile, low);
            }
            batch.tiles.push_back(row);
        }
        if (!passNode)
            return true;
        ctx.UploadDataToBuffer(batch.table,
                               batch.tiles.data(),
                               batch.tiles.size() * sizeof(ShadowTile),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        // Keep the command mask and task count unchanged. Append the same
        // camera-relative swept planes used by GPU Scene to this flight's
        // existing table upload. The optional tail starts at a 16-byte boundary.
        const uint32_t taskEnd = uint32_t(batch.work.size());
        uint32_t receiverOffset = 0;
        if (Batched() && !camera && cascades && receivers.size() == cascades &&
            std::ranges::any_of(receivers, [](const auto& hull) { return hull.count != 0; })) {
            const uint32_t start = (taskEnd + 3u) & ~3u;
            receiverOffset = start * sizeof(uint32_t);
            batch.work.resize(start + receivers.size_bytes() / sizeof(uint32_t));
            std::memcpy(batch.work.data() + start, receivers.data(), receivers.size_bytes());
        }
        batch.meshAddress = 0;
        batch.meshHz = {};
        if (Batched() && meshPrograms) {
            const size_t start = (batch.work.size() + 3u) & ~size_t(3);
            batch.work.resize(start + sizeof(meshTable) / sizeof(uint32_t));
            auto table = meshTable;
            table.eye = eye;
            if (camera && useHiz) {
                table.hiz = hizAddress;
                table.hizInfo = hizInfo;
                batch.meshHz = hizLogical;
            }
            if (receiverOffset) {
                table.cascades = cascades;
                table.receivers = ctx.GetBufferDeviceAddress(batch.table) +
                                  batch.tiles.size() * sizeof(ShadowTile) + receiverOffset;
            }
            std::memcpy(batch.work.data() + start, &table, sizeof(table));
            if (batch.diagnosticFrame) {
                std::copy_n(meshTable.ranges, kPlacementCrownBins, batch.diagnosticRanges.begin());
                batch.diagnosticCardCount = table.cardCount;
                std::copy_n(table.cardClusters, table.cardCount, batch.diagnosticCards.begin());
                for (uint32_t bin = 0; bin < SolidBins(); ++bin)
                    batch.diagnosticFullTriangles[bin] = protoSeedCache[bin].indexCount / 3u;
            }
            batch.meshAddress = ctx.GetBufferDeviceAddress(batch.table) +
                                batch.tiles.size() * sizeof(ShadowTile) + start * sizeof(uint32_t);
        }
        if (Batched()) {
            ctx.UploadDataToBuffer(batch.table,
                                   batch.work.data(),
                                   batch.work.size() * sizeof(uint32_t),
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   batch.tiles.size() * sizeof(ShadowTile));
            batch.work.resize(taskEnd);
        }
        auto& frame = rg.PassFrameData<ShadowFrame>(*passNode);
        frame.program = &shadowProgram;
        frame.tileCount = uint32_t(batch.tiles.size());
        frame.viewCount = cascades + uint32_t(mirror);
        if (camera && CanopyLodFlag())
            flags |= kPlacementCullNearFirst;
        frame.push = {ctx.GetBufferDeviceAddress(batch.table),
                      viewsAddress,
                      ctx.GetBufferDeviceAddress(protoTableBuffer),
                      eye,
                      protoTableCount,
                      viewBase,
                      cascades,
                      mirrorView,
                      flags | CanopyLodFlag(),
                      ground[flight].snowLine,
                      ground[flight].contactReach,
                      ground[flight].contactEye,
                      useHiz ? hizAddress : 0,
                      useHiz ? hizInfo : 0,
                      canopyPadding,
                      batch.diagnosticFrame
                          ? ctx.GetBufferDeviceAddress(batch.raw) + batch.verdictOffset
                          : 0};
        std::memcpy(frame.push.prototypeY, prototypeY, sizeof(prototypeY));
        frame.push.minHeightPixels = minHeightPixels;
        frame.push.rows = frame.tileCount;
        frame.push.mirrorXZ = {mirrorEye.x, mirrorEye.z};
        frame.push.mirrorY = mirrorEye.y;
        frame.push.receiverOffset = receiverOffset;
        passNode->SetRecordFn(&RecordShadowCull);
        if (Batched()) {
            const PackPush push{frame.push.tiles,
                                ctx.GetBufferDeviceAddress(batch.packed),
                                frame.tileCount,
                                protoTableCount,
                                batch.viewStride,
                                slotBudget,
                                batch.meshAddress,
                                SolidBins(),
                                0u};
            frame.tileCount = uint32_t(batch.work.size()) - BatchRows;
            frame.viewCount = 1;
            auto& pack = rg.AddComputePass(
                canopy ? (camera ? "CanopyPack" : "CanopyAuxPack")
                       : (camera ? "PlacementBatchPack" : "PlacementBatchAuxPack"));
            pack.AddBufferHint(batch.logical, read);
            pack.AddBufferHint(batch.rawL, read);
            pack.AddBufferHint(batch.packedL, write);
            rg.PassFrameData<PackFrame>(pack) = {&packProgram, push, cascades + uint32_t(mirror)};
            pack.SetRecordFn(&RecordPack);
        }
        return true;
    }

    // Keep graph reads and draw selection identical across the camera,
    // shadow and mirror passes, even before a tile has published.
    void HintDraws(smvk::RenderPass& drawPass,
                   smvk::LogicalBufferHandle views,
                   uint32_t view,
                   bool auxiliary = false) const {
        smvk::BufferSyncRequest vertexRead{};
        vertexRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        vertexRead.barrierMasks.stageMask = smvk::PipelineStageBit_Vertex;
        smvk::BufferSyncRequest indirectRead{};
        indirectRead.barrierMasks.accessMask = smvk::AccessFlags::IndirectCommandRead;
        indirectRead.barrierMasks.stageMask = smvk::PipelineStageBit_DrawIndirect;
        if (meshPrograms) {
            vertexRead.barrierMasks.stageMask = smvk::PipelineStageBit_Vertex |
                                                smvk::PipelineStageBit_Task |
                                                smvk::PipelineStageBit_Mesh;
            indirectRead.barrierMasks.stageMask =
                smvk::PipelineStageBit_DrawIndirect | smvk::PipelineStageBit_Task;
            indirectRead.barrierMasks.accessMask =
                smvk::AccessFlags::IndirectCommandRead | smvk::AccessFlags::ShaderRead;
            for (auto handle : meshInputs)
                drawPass.AddBufferHint(handle, vertexRead);
        }
        drawPass.AddBufferHint(views, vertexRead);
        if (view < ground.size() && ground[view].address)
            drawPass.AddBufferHint(ground[view].heightsL, vertexRead);
        if (Batched()) {
            const auto& batch = (auxiliary ? shadowBatches : cameraBatches)[view];
            if (!batch.tiles.empty()) {
                if (meshPrograms && !batch.meshHz.empty()) {
                    auto taskRead = vertexRead;
                    taskRead.barrierMasks.stageMask = smvk::PipelineStageBit_Task;
                    drawPass.AddBufferHint(batch.meshHz, taskRead);
                }
                drawPass.AddBufferHint(batch.logical, vertexRead);
                drawPass.AddBufferHint(batch.visibleL, vertexRead);
                drawPass.AddBufferHint(batch.packedL, indirectRead);
                for (uint32_t s = 0; s < pass.tileSlots; s += pass.PageSize())
                    drawPass.AddBufferHint(pass.instanceLogicals[s], vertexRead);
            }
            return;
        }
        for (size_t s = 0; s < active.size(); ++s) {
            const auto* vs = VisSet(int32_t(s), view);
            if (!vs)
                continue;
            drawPass.AddBufferHint(pass.instanceLogicals[s], vertexRead);
            const auto* set = auxiliary ? &shadowSets[s * viewBudget + view] : nullptr;
            drawPass.AddBufferHint(set ? set->visibleL : vs->visibleL, vertexRead);
            drawPass.AddBufferHint(set ? set->indirectL : vs->indirectL, indirectRead);
        }
    }

    void DrawVisible(smvk::ResourceManager& ctx,
                     smvk::CommandBuffer& cmd,
                     uint32_t view,
                     uint64_t renderViews,
                     uint32_t renderViewIndex,
                     uint32_t slice = UINT32_MAX,
                     const PlacementRaster* state = nullptr,
                     uint32_t meshQuery = UINT32_MAX,
                     uint32_t meshletPalette = 0) const {
        const bool lods = CanopyLodFlag() != 0;
        const uint32_t solidBins = SolidBins();
        const bool mesh = state && UsesMeshDraws();
        // The entire near/reduced group shares the caller's material. The
        // octahedral group uses a separate atlas and independent fallback.
        for (unsigned group = 0; group <= unsigned(lods); ++group) {
            const bool task = mesh && (!group || MeshCards());
            if (group && mesh)
                state->Bind(cmd, task ? meshPrograms : nullptr, task);
            if (group)
                cmd.PushConstants(offsetof(IRenderer::PushConstants, materialId),
                                  sizeof(octahedralMaterial),
                                  &octahedralMaterial,
                                  smvk::ShaderStage::All);
            if (Batched()) {
                const bool camera = slice == UINT32_MAX;
                const auto& batch = (camera ? cameraBatches : shadowBatches)[view];
                if (batch.tiles.empty())
                    return;
                const uint64_t base = camera ? 0 : uint64_t(slice) * batch.viewStride;
                // PLACEMENT_BATCH_DRAW changes the ground slot to the tile
                // table BDA. firstInstance carries the row and slice offset.
                constexpr uint32_t batchDraw = 0x20000000u;
                const uint64_t tasks = base + (group ? ShadowBatch::CardTaskOffset(slotBudget)
                                                     : ShadowBatch::TaskOffset(slotBudget));
                const PlacementVsPush tail{batch.meshAddress,
                                           task ? ctx.GetBufferDeviceAddress(batch.packed) + tasks
                                                : 0,
                                           renderViews,
                                           renderViewIndex,
                                           batchDraw | ((meshletPalette & 7u) << 24u) |
                                               (group ? 0xc0000000u : (canopy ? 0x80000000u : 0u)),
                                           ctx.GetBufferDeviceAddress(batch.table),
                                           ground[view].contacts};
                cmd.PushConstants(
                    kPlacementVsPushOffset, sizeof(tail), &tail, smvk::ShaderStage::All);
                if (task) {
                    if (!group && meshQuery != UINT32_MAX)
                        cmd.BeginPrimitiveCount(meshQuery);
                    cmd.DrawMeshTasksIndirectCount(
                        batch.packed,
                        tasks,
                        batch.packed,
                        base + group * sizeof(uint32_t),
                        (group ? protoTableCount - solidBins : solidBins) * slotBudget,
                        sizeof(PlacementTaskCommand));
                    if (!group && meshQuery != UINT32_MAX)
                        cmd.EndPrimitiveCount(meshQuery);
                    continue;
                }
                const uint32_t start = group ? solidBins : 0u;
                cmd.DrawIndexedIndirectCount(
                    batch.packed,
                    base + 16 + start * slotBudget * kPlacementIndirectStride,
                    batch.packed,
                    base + group * sizeof(uint32_t),
                    (group ? protoTableCount - solidBins : solidBins) * slotBudget,
                    kPlacementIndirectStride);
                continue;
            }
            for (size_t s = 0; s < active.size(); ++s) {
                const auto* vs = VisSet(int32_t(s), view);
                if (!vs)
                    continue;
                const auto* set =
                    slice == UINT32_MAX ? nullptr : &shadowSets[s * viewBudget + view];
                const uint64_t indices = set ? ctx.GetBufferDeviceAddress(set->visible) +
                                                   sizeof(uint32_t) * slice *
                                                       pass.desc.maxInstancesPerTile *
                                                       (lods ? 2 : 1)
                                             : vs->VisibleAddress(ctx);
                const smvk::BufferHandle commands =
                    set ? smvk::BufferHandle(set->indirect) : vs->IndirectBuffer();
                const uint64_t base = set ? ShadowSet::CommandOffset(slice) : 0;
                const PlacementVsPush tail{indices,
                                           pass.TileInstancesAddress(ctx, uint32_t(s)),
                                           renderViews,
                                           renderViewIndex,
                                           group ? 0xc0000000u : (canopy ? 0x80000000u : 0u),
                                           RootAddress(view, s),
                                           ground[view].contacts};
                cmd.PushConstants(
                    kPlacementVsPushOffset, sizeof(tail), &tail, smvk::ShaderStage::All);
                cmd.DrawIndexedIndirect(
                    commands,
                    base + (group ? uint64_t(solidBins) * kPlacementIndirectStride : 0),
                    group ? protoTableCount - solidBins : solidBins,
                    kPlacementIndirectStride);
            }
        }
    }
    // The prototype table the renderer registers once per mesh-table change:
    // builds the per-proto rows (bounds + species distance from the layer's
    // prototypes, index range from the seeds) and uploads them as a read-only
    // BDA buffer. A re-registration re-uploads; the NEXT RecordCullChain
    // recording captures its BDA by value (an already-recorded pass never sees
    // a later re-registration).
    bool SeedIndirect(smvk::ResourceManager& ctx,
                      smvk::RenderGraph& rg,
                      uint32_t view,
                      const PlacementIndirectCmd* seeds,
                      uint32_t cmdCount) {
        if (view >= viewBudget)
            return false;
        if (!seeds || cmdCount == 0 || cmdCount > kPlacementMaxProtos)
            return false;
        const uint32_t protoCount = layer ? uint32_t(layer->prototypes.size()) : 0u;
        if (batchCanopy && (!CanopyLodFlag() || cmdCount > BatchBins))
            return false;
        if (Batched() && !canopy && (cmdCount != protoCount || cmdCount > kPlacementCrownBins))
            return false;
        if (CanopyLodFlag() && cmdCount != 3 * protoCount)
            return false;
        const uint32_t n = CanopyLodFlag() ? cmdCount : std::min(cmdCount, protoCount);
        if (n == 0)
            return false;
        // Idempotence: the per-frame call is a no-op unless the mesh table
        // (seeds) or the layer prototype list (bounds/distance) changed.
        if (!protoTableBuffer.empty() && protoTableCount == n &&
            protoSeedProtoCount == protoCount && protoSeedCache.size() == n &&
            (!canopy || std::memcmp(seasonal, seasonalCache, sizeof(seasonal)) == 0) &&
            std::memcmp(protoSeedCache.data(), seeds, n * sizeof(PlacementIndirectCmd)) == 0)
            return true;
        std::vector<PlacementProtoRow> rows(n);
        float maxPivotRadius = 0.f;
        for (uint32_t i = 0; i < n; ++i) {
            const Prototype& p = layer->prototypes.at(i % protoCount);
            const glm::vec3 center = (p.boundsMin + p.boundsMax) * 0.5f;
            const glm::vec3 halfDiag = (p.boundsMax - p.boundsMin) * 0.5f;
            rows[i].bounds = glm::vec4(center, glm::length(halfDiag));
            maxPivotRadius = std::max(maxPivotRadius, glm::length(center) + rows[i].bounds.w);
            rows[i].drawDistance = p.maxDrawDistance;
            rows[i].indexCount = seeds[i].indexCount;
            rows[i].firstIndex = seeds[i].firstIndex;
            rows[i].vertexOffset = seeds[i].vertexOffset;
            if (canopy && i < kPlacementCrownBins) {
                const auto& r = seasonal[i];
                if (r.x && r.x <= r.y && r.y <= r.z && r.z <= r.w && r.w == seeds[i].indexCount)
                    rows[i].seasonal = r;
            }
        }
        if (!protoTableLogical.empty())
            rg.FreeBuffer(protoTableLogical);
        protoTableBuffer = ctx.CreateBuffer(
            n * sizeof(PlacementProtoRow), smvk::BufferType_Storage, "placement proto table");
        if (protoTableBuffer.empty())
            return false;
        ctx.UploadDataToBuffer(protoTableBuffer,
                               rows.data(),
                               n * sizeof(PlacementProtoRow),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead,
                               0,
                               0);
        protoTableLogical = rg.AddExternalBuffer(protoTableBuffer, "placement proto table");
        protoTableCount = n;
        canopyPadding = maxPivotRadius * layer->config.maxScale;
        protoSeedCache.assign(seeds, seeds + n);
        if (canopy)
            std::copy_n(seasonal, kPlacementCrownBins, seasonalCache);
        protoSeedProtoCount = protoCount;
        return !protoTableLogical.empty();
    }

    // ---- THE FRAME TICK -------------------------------------------------
    // Records the scatter (+ constraint) dispatches for newly activated
    // tiles into the CURRENT frame's graph. The interests are world-XZ
    // rects (glm::vec4 minX/minZ/maxX/maxZ, half-open). Tiles published
    // in an EARLIER frame become drawable (their chain is ordered by
    // the graph's external-buffer edges — no count readback).
    //
    // THE CONSTRAINT PACING: when the layer min-spaces, AT MOST ONE tile
    // runs its constraint trio per frame. The shared scratch (head/next)
    // and the params are UPLOADS — host-side deferred, all landing at
    // this frame's flush — so two trios in one frame would have the
    // second tile's uploads overwrite the first's before either pass
    // executes, and no rendergraph barrier can restore per-tile state
    // (the review's finding). The per-tile ALIVE flags are separate
    // buffers (per ActiveTile), so the ONE-trio pacing is purely a
    // scratch/params serialization; deferred tiles re-request next frame
    // (still in window, still unpublished on the CPU mirror).
    [[nodiscard]] static uint64_t ProgramRevisionHash(const PlacementSystem::LayerBinding& layer,
                                                      const DependencyVersions& deps,
                                                      uint32_t ecoChannels,
                                                      uint32_t channel = UINT32_MAX) {
        uint64_t h = 2166136261u;
        const auto mix = [&h](uint64_t v) {
            h ^= v;
            h *= 16777619ull;
        };
        mix(deps.terrain);
        mix(deps.biome);
        mix(deps.prototypes);
        mix(deps.gameplay);
        mix(layer.program.graphSeed);
        mix(layer.program.nodeId);
        mix(layer.program.acceptIndex);
        mix(ecoChannels);
        mix(channel);
        // An edit to any generation input must invalidate resident tiles
        // even when the caller has not bumped a dependency version.
        mix(layer.config.candidatesPerTile);
        if (layer.spline)
            mix(layer.spline->hash());
        mix(glm::floatBitsToUint(layer.config.densityScale));
        mix(glm::floatBitsToUint(layer.config.minScale));
        mix(glm::floatBitsToUint(layer.config.maxScale));
        mix(glm::floatBitsToUint(layer.config.minSpacing));
        mix(layer.config.slopeToRock ? 1u : 0u);
        mix(glm::floatBitsToUint(layer.config.slopeThresholdDeg));
        mix(layer.prototypes.size());
        for (size_t i = 0; i < layer.prototypes.size(); ++i)
            mix(glm::floatBitsToUint(layer.prototypes.at(uint32_t(i)).weight));
        for (const FieldInstr& i : layer.program.instrs) {
            mix(static_cast<uint64_t>(i.op));
            mix(i.a);
            mix(i.b);
            for (int k = 0; k < 4; ++k)
                mix(glm::floatBitsToUint(i.params[k]));
        }
        return h;
    }
    // Convert priority-ordered world interests to a bounded set of whole
    // placement tiles. Never request more active tiles than GPU slots:
    // otherwise adjacent interested tenants evict/regenerate each other
    // every frame (e.g. 64m camera radius => 3x3 tiles for 8 slots).
    // Within each interest prefer tiles nearest its center; ties have a
    // stable coordinate order so motion/teleports do not shuffle arbitrarily.
    // Output consists of half-open one-tile rects, directly consumable by
    // the existing UpdateResidency contract.
    static void BudgetTileInterests(const glm::vec4* interests,
                                    size_t interestCount,
                                    float tileSize,
                                    size_t maxTiles,
                                    std::vector<glm::vec4>& out,
                                    const PlacementSpline* spline = nullptr) {
        out.clear();
        if (!interests || !(tileSize > 0.0f) || maxTiles == 0)
            return;
        std::vector<TileID> keys;
        keys.reserve(maxTiles);
        struct RankedTile {
            TileID key;
            double distanceSquared;
        };
        for (size_t r = 0; r < interestCount && keys.size() < maxTiles; ++r) {
            const glm::vec4 rect = interests[r];
            if (!(rect.z > rect.x && rect.w > rect.y))
                continue;
            const int64_t x0 = int64_t(std::floor(double(rect.x) / tileSize));
            const int64_t z0 = int64_t(std::floor(double(rect.y) / tileSize));
            const int64_t x1 = int64_t(std::ceil(double(rect.z) / tileSize)) - 1;
            const int64_t z1 = int64_t(std::ceil(double(rect.w) / tileSize)) - 1;
            const double cx = (double(rect.x) + rect.z) * 0.5;
            const double cz = (double(rect.y) + rect.w) * 0.5;
            std::vector<RankedTile> candidates;
            for (int64_t z = z0; z <= z1; ++z) {
                for (int64_t x = x0; x <= x1; ++x) {
                    if (x < std::numeric_limits<int32_t>::min() ||
                        x > std::numeric_limits<int32_t>::max() ||
                        z < std::numeric_limits<int32_t>::min() ||
                        z > std::numeric_limits<int32_t>::max())
                        continue;
                    const TileID key{int32_t(x), 0, int32_t(z)};
                    if (spline) {
                        const glm::vec2 lo = glm::vec2(float(x), float(z)) * tileSize;
                        if (!spline->overlaps(lo, lo + tileSize))
                            continue;
                    }
                    if (std::find(keys.begin(), keys.end(), key) != keys.end())
                        continue;
                    const double dx = (double(x) + 0.5) * tileSize - cx;
                    const double dz = (double(z) + 0.5) * tileSize - cz;
                    candidates.push_back({key, dx * dx + dz * dz});
                }
            }
            std::sort(
                candidates.begin(), candidates.end(), [](const RankedTile& a, const RankedTile& b) {
                    if (a.distanceSquared != b.distanceSquared)
                        return a.distanceSquared < b.distanceSquared;
                    if (a.key.z != b.key.z)
                        return a.key.z < b.key.z;
                    return a.key.x < b.key.x;
                });
            for (const RankedTile& tile : candidates) {
                if (keys.size() == maxTiles)
                    break;
                keys.push_back(tile.key);
                const float x = float(tile.key.x) * tileSize;
                const float z = float(tile.key.z) * tileSize;
                out.emplace_back(x, z, x + tileSize, z + tileSize);
            }
        }
    }

    void BeginFrame(smvk::ResourceManager& ctx,
                    smvk::RenderGraph& rg,
                    const glm::vec4* interests,
                    size_t interestCount,
                    const DependencyVersions& deps) {
        if (!created)
            return;
        // Each candidate emits at most one row. An edit that exceeds the
        // allocated bound must never publish an arbitrary atomic prefix.
        // Leave the previous revision live until the host resizes or reverts.
        if (layer->config.candidatesPerTile > pass.desc.maxInstancesPerTile) {
            if (!capacityRefused)
                std::fprintf(stderr,
                             "[Placement] %u candidates exceed tile capacity %u, retaining "
                             "previous generation\n",
                             layer->config.candidatesPerTile,
                             pass.desc.maxInstancesPerTile);
            capacityRefused = true;
            return;
        }
        capacityRefused = false;
        // 0) The PROGRAM REFRESH: the graph SSA re-uploads when the
        // hashed inputs changed (an editor density edit + a bumped dep
        // version — the review's finding: the once-at-Create upload
        // served stale instructions to tiles regenerating under the
        // new graph). The upload is a TRANSFER write consumed by the
        // SAME frame's scatter at COMPUTE scope — a one-hop barrier,
        // never the stranded-write hazard class.
        {
            const uint64_t rev = ProgramRevisionHash(*layer, deps, HarvestChannels(), maskChannel);
            if (rev != programRevision || !program.Valid()) {
                if (!program.Upload(
                        ctx, rg, layer->program, layer->programId, rev, HarvestChannels())) {
                    // The graph became non-GPU-evaluable: refuse the
                    // frame's activations rather than scatter with the
                    // STALE program (the caller's CPU oracle owns the
                    // layer until the graph is evaluable again).
                    return;
                }
                if (programRevision != 0 && programRevision != rev)
                    system.invalidateLayer(layer->programId);
                programRevision = rev;
            }
        }
        using Clock = std::chrono::steady_clock;
        const auto beginTick = Clock::now();
        double harvestMs = 0;
        size_t sourceBytes = 0;
        // 1) The residency tick (tokens + half-open interest math).
        std::vector<PlacementSystem::ActivationRequest> acts;
        std::vector<glm::vec4> boundedInterests;
        if (fullCanopy) {
            const bool refresh = !coverageReady || canopyRevision != deps;
            if (refresh) {
                if (!CollectCanopyTiles(hfield->meta, *masks, haloMeters, canopyTiles))
                    throw std::runtime_error("cannot read the full canopy density grid");
                coverageReady = true;
                canopyRevision = deps;
                std::fprintf(stderr,
                             "[CanopyCoverage] painted=%zu slots=%u tile=%.0f world=%.0f%s\n",
                             canopyTiles.size(),
                             slotBudget,
                             tileSize,
                             hfield->meta.worldSize,
                             canopyTiles.size() > slotBudget ? " nearest painted tiles" : "");
            }
            // Only oversized worlds depend on the camera. Quantize to a
            // tile so walking does not churn the far edge every frame.
            const glm::vec2 cell = glm::floor(canopyEye / tileSize);
            if (canopyTiles.size() > slotBudget && (refresh || cell != coverageCell)) {
                coverageCell = cell;
                PrioritizeCanopyTiles(canopyTiles, (cell + .5f) * tileSize, slotBudget);
            } else if (!refresh) {
                size_t current = 0;
                for (const auto& tile : active) {
                    if (!tile.published)
                        continue;
                    const auto* t = system.findTile(tile.key.programId, tile.key.tile);
                    if (t && t->state == TileState::Resident && t->generation == tile.generation &&
                        t->deps == deps)
                        ++current;
                }
                if (current == std::min<size_t>(canopyTiles.size(), slotBudget))
                    return;
            }
        } else {
            BudgetTileInterests(interests,
                                interestCount,
                                tileSize,
                                size_t(slotBudget),
                                boundedInterests,
                                layer->spline);
        }
        const std::span<const glm::vec4> wanted =
            fullCanopy ? std::span<const glm::vec4>(canopyTiles)
                             .first(std::min<size_t>(slotBudget, canopyTiles.size()))
                       : std::span<const glm::vec4>(boundedInterests);
        system.UpdateResidency(layer->programId,
                               tileSize,
                               wanted.data(),
                               wanted.size(),
                               deps,
                               fullCanopy ? wanted.size() : size_t(slotBudget),
                               acts);
        // Keep the GPU slot map consistent with CPU residency evictions:
        // otherwise old GPU tenants stay visible forever and a later
        // return to an evicted tile may skip regeneration.
        bool flushedForEviction = false;
        for (size_t s = 0; s < active.size(); ++s) {
            if (!active[s].published)
                continue;
            if (system.findTile(active[s].key.programId, active[s].key.tile))
                continue;
            // Submit pending frame uploads once before retiring old tile
            // buffers. Otherwise deferred destruction drains the queues
            // synchronously, including copies unrelated to these tiles.
            if (!flushedForEviction) {
                ctx.FlushUploadsLocal();
                flushedForEviction = true;
            }
            active[s].Destroy(rg);
            slots.Release(int32_t(s));
        }
        // 2) Preflight the complete tenant before touching a live GPU slot.
        // Failed harvests/uploads/constraints cancel their CPU token and
        // leave the previous published tile intact for the next retry.
        uint32_t conTrioThisFrame = 0;
        const bool wantsCon = layer->config.minSpacing > 0.0f;
        auto harvest = [&](size_t i, WorldTileData& dst) {
            const auto& id = acts[i].key.tile;
            return BuildWorldTileDomain(
                *hfield, *masks, tileSize, id.x, id.z, haloMeters, dst, harvestStride, maskChannel);
        };
        std::vector<WorldTileData> prepared;
        if (canopy && !wantsCon && acts.size() >= 8) {
            if (!triedWorkers) {
                triedWorkers = true;
                try {
                    harvestWorkers = std::make_unique<smvk::ThreadPool>(3);
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "[Placement] serial harvest (%s)\n", e.what());
                }
            }
            if (harvestWorkers) {
                const auto start = Clock::now();
                prepared.resize(acts.size());
                std::atomic<size_t> next{0};
                auto work = [&] {
                    for (;;) {
                        const auto i = next.fetch_add(1, std::memory_order_relaxed);
                        if (i >= prepared.size())
                            return;
                        if (!harvest(i, prepared[i]))
                            prepared[i] = {};
                    }
                };
                std::array<std::future<void>, 3> jobs;
                try {
                    for (size_t j = 0; j < harvestWorkers->size(); ++j)
                        jobs[j] = harvestWorkers->enqueue(work);
                    work();
                    for (auto& job : jobs)
                        if (job.valid())
                            job.get();
                } catch (...) {
                    // A failing source or enqueue must not outlive the borrowed inputs.
                    for (auto& job : jobs)
                        if (job.valid())
                            job.wait();
                    throw;
                }
                harvestMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            }
        }
        for (size_t i = 0; i < acts.size(); ++i) {
            const auto& a = acts[i];
            const auto cancel = [&]() {
                (void)system.CancelActivation(a.key, a.generation, a.regenerate);
            };
            if (wantsCon && conTrioThisFrame >= 1) {
                cancel();
                continue;
            }
            // Assemble resources away from the current slot tenant. The
            // staging object's rendergraph handles are explicitly released
            // on failure; no failed job leaves a generating CPU token.
            ActiveTile pending;
            const auto start = Clock::now();
            if (!prepared.empty()) {
                pending.data = std::move(prepared[i]);
                pending.data.domain.field = &pending.data.heights;
            }
            if (prepared.empty() ? !harvest(i, pending.data) : !pending.data.heights.valid()) {
                std::fprintf(stderr,
                             "[Placement] world tile {%d,%d} "
                             "harvest refused; activation will retry\\n",
                             a.key.tile.x,
                             a.key.tile.z);
                cancel();
                continue;
            }
            harvestMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            if (batchCanopy) {
                const auto& samples = pending.data.heights.heights;
                const auto [low, high] = std::minmax_element(samples.begin(), samples.end());
                pending.heightRange = {*low, *high};
            }
            const bool hasStands = canopy && !pending.data.stands.empty();
            sourceBytes += (pending.data.heights.heights.size() + pending.data.eco.weights.size() +
                            pending.data.stands.size()) *
                           sizeof(float);
            if (!pending.hf.Upload(ctx, rg, pending.data.heights)) {
                pending.Destroy(rg);
                cancel();
                continue;
            }
            const bool wantsEco = ProgramUsesEcotopeMask(layer->program);
            if ((hasStands && !wantsEco) ||
                (wantsEco && !pending.eco.Upload(ctx, rg, pending.data.eco, pending.data.stands))) {
                pending.Destroy(rg);
                cancel();
                continue;
            }
            const PlacementProgramView pv = program.View(ctx);
            PlacementEcoView ecoView;
            if (wantsEco) {
                ecoView = pending.eco.View(ctx);
                const PlacementEcoView cpuSide = PlacementEcoMaskGpu::ViewOf(pending.data.eco);
                ecoView.ox = cpuSide.ox;
                ecoView.oz = cpuSide.oz;
                ecoView.sx = cpuSide.sx;
                ecoView.sz = cpuSide.sz;
            }
            PlacementSystem::LayerBinding tileLayer = *layer;
            HeightfieldDomain tileDom = pending.data.domain;
            tileDom.field = &pending.data.heights;
            tileLayer.heightfield = &tileDom;
            tileLayer.ecotope = wantsEco ? &pending.data.eco : nullptr;
            ScatterBDAs bdas{};
            bdas.heights = pending.hf.Address(ctx);
            PlacementDomainParams prm{};
            const bool valid = FillScatterParams(tileLayer, pv, ecoView, bdas, prm);
            // Heightfield placement has no triangle index buffer. Point
            // that slot at the uint32 stand table after the density plane.
            if (valid && hasStands)
                prm.idxBDA = ecoView.bda + sizeof(float) * pending.data.eco.weights.size();
            if (!valid || !pending.params.Upload(ctx, rg, prm, tileLayer.spline) ||
                (tileLayer.spline && tileLayer.spline->settings().band &&
                 !pending.field.Create(ctx, rg))) {
                std::fprintf(stderr,
                             "[Placement] world tile {%d,%d} "
                             "scatter params refused; activation will retry\\n",
                             a.key.tile.x,
                             a.key.tile.z);
                pending.Destroy(rg);
                cancel();
                continue;
            }

            PlacementConParams conPrm{};
            if (wantsCon) {
                const ConstraintVolume vol = ConstraintVolumeForLayer(tileLayer);
                if (!PlacementConstraint::FillConParams(tileLayer, a.key.tile, vol, conPrm)) {
                    // An unsupported constraint must NEVER publish a zeroed
                    // alive mask: that would silently cull every instance.
                    std::fprintf(stderr,
                                 "[Placement] world tile {%d,%d} "
                                 "constraint volume exceeds GPU limits; no GPU draw\\n",
                                 a.key.tile.x,
                                 a.key.tile.z);
                    pending.Destroy(rg);
                    cancel();
                    continue;
                }
                const size_t aliveElems = 2 * size_t(pass.desc.maxInstancesPerTile);
                pending.aliveBuffer = ctx.CreateBuffer(
                    sizeof(uint32_t) * aliveElems, smvk::BufferType_Storage, "placement con alive");
                pending.aliveL =
                    pending.aliveBuffer.empty()
                        ? smvk::LogicalBufferHandle{}
                        : rg.AddExternalBuffer(pending.aliveBuffer, "placement con alive");
                if (pending.aliveBuffer.empty() || pending.aliveL.empty()) {
                    smvk::OnResourceExhaustion("placement con alive");
                    pending.Destroy(rg);
                    cancel();
                    continue;
                }
                pending.aliveBDA = ctx.GetBufferDeviceAddress(pending.aliveBuffer);
                if (pending.aliveBDA == 0) {
                    pending.Destroy(rg);
                    cancel();
                    continue;
                }
                // C-heap scratch, not an STL allocation. Stage the whole
                // zeroed mask before replacing the previous GPU tenant.
                void* zeros = std::calloc(aliveElems, sizeof(uint32_t));
                if (!zeros) {
                    pending.Destroy(rg);
                    cancel();
                    continue;
                }
                ctx.UploadDataToBuffer(pending.aliveBuffer,
                                       zeros,
                                       sizeof(uint32_t) * aliveElems,
                                       smvk::PipelineStageBit_Transfer,
                                       smvk::AccessFlags::TransferWrite,
                                       0,
                                       0);
                std::free(zeros);
            }
            // Only a successfully staged activation may claim/replace a
            // slot; old draws remain valid throughout failure/retry.
            const int32_t existing = slots.Find(a.key);
            const int32_t slot = existing >= 0 ? existing : slots.Claim(a.key);
            if (slot < 0) {
                pending.Destroy(rg);
                cancel();
                continue;
            }
            ActiveTile& at = active[size_t(slot)];
            if (existing < 0 && at.key.programId != 0)
                system.ForgetTile(at.key); // GPU LRU replaced its CPU mirror
            // Regeneration and LRU replacement can retire a live tenant
            // after the new tile has queued its own copies.
            if (at.published)
                ctx.FlushUploadsLocal();
            at.Destroy(rg);
            at = std::move(pending);
            at.key = a.key;
            at.generation = a.generation;
            at.slot = slot;
            at.data.domain.field = &at.data.heights; // rebind after move
            pass.ClearTile(ctx, uint32_t(slot));
            PlacementScatterPush push{};
            BuildScatterPush(tileLayer,
                             a.key.tile,
                             pass.TileInstancesAddress(ctx, uint32_t(slot)),
                             pass.TileCountAddress(ctx, uint32_t(slot)),
                             at.params.Address(ctx),
                             push);
            if (canopy)
                push.flags |= 4u;
            if (hasStands)
                push.flags |= 16u;
            const auto fieldFlags =
                scatter.fieldsModule.empty() || scatter.fieldsCanopy != canopy
                    ? 0u
                    : program.HeightfieldFlags(
                          fieldMode, tileLayer, canopy, pass.desc.maxInstancesPerTile, fieldBudget);
            if (fieldMode != PlacementFieldMode::Baseline) {
                if (fieldFlags)
                    ++fieldDispatches;
                else
                    ++fieldFallbacks;
                fieldFlagsSeen |= fieldFlags;
            }
            push.flags |= fieldFlags;
            if (!at.field.logical.empty())
                at.field.Rasterize(rg, scatter.hfProgram, at.params.logical, push);
            smvk::RenderPass& eval = PlacementScatterPrograms::AddScatterPass(
                rg,
                pass,
                uint32_t(slot),
                {at.hf.heightsL, at.eco.weightsL, program.instrsL},
                at.params.logical,
                canopy && fieldFlags ? "PlacementCanopyMask" : "PlacementWorldScatter");
            if (!at.field.logical.empty())
                at.field.Hint(eval, false);
            if (!crownLogical.empty()) {
                push.flags |= 8u;
                push.crownHeights = ctx.GetBufferDeviceAddress(crownBuffer) +
                                    uint64_t(slot) * CrownCells * sizeof(float);
                std::copy_n(crownTops, 8, push.crownTops);
                smvk::BufferSyncRequest write{};
                write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
                eval.AddBufferHint(crownLogical, write);
            }
            ScatterEvalFrame& eFrame = rg.PassFrameData<ScatterEvalFrame>(eval);
            eFrame.program = fieldFlags ? &scatter.fieldsProgram : &scatter.hfProgram;
            eFrame.push = push;
            eval.SetRecordFn(&RecordScatterEval);
            if (wantsCon) {
                constraint.UploadParams(ctx, conPrm);
                constraint.Clear(ctx);
                PlacementConPush conPush{};
                PlacementConstraint::BuildConPush(pass.TileInstancesAddress(ctx, uint32_t(slot)),
                                                  constraint.HeadAddress(ctx),
                                                  constraint.NextAddress(ctx),
                                                  at.aliveBDA,
                                                  constraint.ParamsAddress(ctx),
                                                  pass.TileCountAddress(ctx, uint32_t(slot)),
                                                  conPush);
                const uint32_t width = tileLayer.config.candidatesPerTile;
                smvk::RenderPass& cBuild =
                    PlacementConstraint::AddBuildPass(rg,
                                                      constraint,
                                                      pass.instanceLogicals[size_t(slot)],
                                                      pass.countLogicals[size_t(slot)]);
                ConstraintFrame& bFrame = rg.PassFrameData<ConstraintFrame>(cBuild);
                bFrame.program = &constraint.buildProgram;
                bFrame.push = conPush;
                bFrame.width = width;
                cBuild.SetRecordFn(&RecordConstraint);
                smvk::RenderPass& cElect =
                    PlacementConstraint::AddElectPass(rg,
                                                      constraint,
                                                      pass.instanceLogicals[size_t(slot)],
                                                      pass.countLogicals[size_t(slot)],
                                                      at.aliveL);
                ConstraintFrame& eFrame = rg.PassFrameData<ConstraintFrame>(cElect);
                eFrame.program = &constraint.electProgram;
                eFrame.push = conPush;
                eFrame.width = width;
                cElect.SetRecordFn(&RecordConstraint);
                smvk::RenderPass& cKill =
                    PlacementConstraint::AddKillPass(rg,
                                                     constraint,
                                                     pass.instanceLogicals[size_t(slot)],
                                                     pass.countLogicals[size_t(slot)],
                                                     at.aliveL);
                ConstraintFrame& kFrame = rg.PassFrameData<ConstraintFrame>(cKill);
                kFrame.program = &constraint.killProgram;
                kFrame.push = conPush;
                kFrame.width = width;
                cKill.SetRecordFn(&RecordConstraint);
                ++conTrioThisFrame;
            }
            at.published = true;
            (void)slots.Finish(slot, a.key, slots.slots[size_t(slot)].generation);
            (void)system.PublishActivation(a.key, a.generation);
        }
        if (fullCanopy && !acts.empty()) {
            const auto count = std::count_if(
                active.begin(), active.end(), [](const auto& t) { return t.published; });
            std::fprintf(stderr,
                         "[CanopyCoverage] published=%zu required=%zu\n",
                         size_t(count),
                         wanted.size());
        }
        if (acts.size() >= 16)
            std::fprintf(
                stderr,
                "[Placement] activation tiles=%zu bytes=%zu harvest=%.3f ms total=%.3f ms\n",
                acts.size(),
                sourceBytes,
                harvestMs,
                std::chrono::duration<double, std::milli>(Clock::now() - beginTick).count());
    }

    // The flight has retired. Check every counted draw, including empty
    // ranges, against the corresponding cull output without mapping live data.
    // Returns the triangle count entering the task stage across the checked views.
    uint64_t CheckPackedDraws(smvk::ResourceManager& ctx,
                              const ShadowBatch& batch,
                              uint64_t frame,
                              bool auxiliary) const {
        const uint32_t views = batch.recordedViews;
        using Cmd = PlacementIndirectCmd;
        const size_t rows = batch.tiles.size();
        if (!rows || !views)
            return 0;
        uint64_t taskTotal = 0;
        std::vector<glm::uvec4> verdicts;
        if (batch.diagnosticFrame) {
            verdicts.resize(views * BatchRows);
            if (!ctx.DownloadDataFromBuffer(batch.raw,
                                            verdicts.data(),
                                            verdicts.size() * sizeof(glm::uvec4),
                                            batch.verdictOffset))
                throw std::runtime_error("canopy tile verdict readback failed");
        }
        std::vector<Cmd> raw(rows * batch.slices * BatchBins);
        std::vector<uint32_t> packed(views * batch.viewStride / sizeof(uint32_t));
        if (!ctx.DownloadDataFromBuffer(batch.raw, raw.data(), raw.size() * sizeof(Cmd)) ||
            !ctx.DownloadDataFromBuffer(
                batch.packed, packed.data(), packed.size() * sizeof(uint32_t)))
            throw std::runtime_error("placement diagnostic readback failed");
        const uint32_t solid = SolidBins();
        for (uint32_t view = 0; view < views; ++view) {
            const auto* base = packed.data() + view * batch.viewStride / sizeof(uint32_t);
            uint32_t used[2]{};
            uint64_t instances = 0, triangles = 0, skipped = 0;
            uint64_t candidates = 0, scheduled = 0, taskTriangles = 0;
            uint32_t rejected[3]{}, tiny = 0;
            for (size_t r = 0; r < rows; ++r) {
                if (!(batch.work[r] & (1u << view)))
                    continue;
                uint32_t offset = 0;
                for (uint32_t bin = 0; bin < protoTableCount; ++bin) {
                    const auto& c = raw[(r * batch.slices + view) * BatchBins + bin];
                    const uint32_t size = VisibleStride();
                    if (c.firstInstance !=
                            (r << 20u) + batch.VisibleSlice(r, view) * size + offset ||
                        c.instanceCount > size - offset)
                        throw std::runtime_error("placement visible range mismatch");
                    offset += c.instanceCount;
                    if (!c.instanceCount || !c.indexCount)
                        continue;
                    const uint32_t index = bin < solid ? used[0]++ : solid * slotBudget + used[1]++;
                    if (std::memcmp(base + 4 + index * 5, &c, sizeof(c)) != 0)
                        throw std::runtime_error("placement indirect command mismatch");
                    if (bin < solid && batch.meshAddress) {
                        const auto& range = batch.diagnosticFrame ? batch.diagnosticRanges[bin]
                                                                  : meshTable.ranges[bin];
                        const uint32_t tier = c.indexCount <= range.permanent   ? 0u
                                              : c.indexCount <= range.sheltered ? 1u
                                              : c.indexCount <= range.winter    ? 2u
                                                                                : 3u;
                        const uint32_t clusters = range.meshletEnds[0] && tier < 3
                                                      ? range.meshletEnds[tier]
                                                      : range.count;
                        candidates += uint64_t(range.count) * c.instanceCount;
                        scheduled += uint64_t(clusters) * c.instanceCount;
                        // Mixed meshlets still emit triangles for hidden seasonal parts.
                        // Only the validated prefix layout shortens the actual dispatch.
                        const auto full = batch.diagnosticFrame
                                              ? batch.diagnosticFullTriangles[bin]
                                              : protoSeedCache[bin].indexCount / 3u;
                        taskTriangles += uint64_t(c.instanceCount) *
                                         (range.meshletEnds[0] ? c.indexCount / 3u : full);
                        const PlacementTaskCommand expected{(clusters + 31u) / 32u,
                                                            c.instanceCount,
                                                            1u,
                                                            c.firstInstance,
                                                            range.first,
                                                            clusters,
                                                            tier | (range.meshletEnds[0] << 2u),
                                                            view};
                        const auto* data = base + ShadowBatch::TaskOffset(slotBudget) / 4u;
                        if (std::memcmp(
                                data + index * sizeof(expected) / 4u, &expected, sizeof(expected)))
                            throw std::runtime_error("placement task dispatch mismatch");
                    } else if (batch.meshAddress && bin >= solid &&
                               (batch.diagnosticFrame ? batch.diagnosticCardCount
                                                      : meshTable.cardCount)) {
                        const auto cluster = batch.diagnosticFrame
                                                 ? batch.diagnosticCards[bin - solid]
                                                 : meshTable.cardClusters[bin - solid];
                        const PlacementTaskCommand expected{(c.instanceCount + 31u) / 32u,
                                                            1u,
                                                            1u,
                                                            c.firstInstance,
                                                            cluster,
                                                            c.instanceCount,
                                                            0u,
                                                            view};
                        const auto* data = base + ShadowBatch::CardTaskOffset(slotBudget) / 4u;
                        if (std::memcmp(data + (used[1] - 1u) * sizeof(expected) / 4u,
                                        &expected,
                                        sizeof(expected)))
                            throw std::runtime_error("placement card task dispatch mismatch");
                    }
                    instances += c.instanceCount;
                    triangles += uint64_t(c.instanceCount) * (c.indexCount / 3u);
                }
                if (!verdicts.empty()) {
                    const auto v = verdicts[view * BatchRows + r];
                    if (v.x > 2 || (v.x && offset))
                        throw std::runtime_error("placement tile rejection mismatch");
                    ++rejected[v.x];
                    tiny += v.z;
                    if (v.x)
                        skipped += v.y;
                }
            }
            if (used[0] != base[0] || used[1] != base[1])
                throw std::runtime_error("placement indirect count mismatch");
            std::fprintf(stderr,
                         "[%s] retired=%llu %s=%u tiles=%zu draws=%u instances=%llu "
                         "triangles=%llu frustum=%u terrainHZB=%u skipped=%llu tiny=%u "
                         "meshletsScheduled=%llu meshletsFull=%llu taskTriangles=%llu layer=%u\n",
                         canopy ? "CanopyBatch" : "PlacementBatch",
                         (unsigned long long)frame,
                         auxiliary ? "aux" : "camera",
                         view,
                         rows,
                         used[0] + used[1],
                         (unsigned long long)instances,
                         (unsigned long long)triangles,
                         rejected[1],
                         rejected[2],
                         (unsigned long long)skipped,
                         tiny,
                         (unsigned long long)scheduled,
                         (unsigned long long)candidates,
                         (unsigned long long)taskTriangles,
                         diagnosticLayer);
            taskTotal += taskTriangles;
        }
        return taskTotal;
    }

    // ---- THE CULL CHAIN (per view) -------------------------------------
    // The canopy batches visibility and compacts counted draws across
    // resident tiles. Other layers use cull -> prefix -> scatter -> drawbuild.
    // Overlapping frames require distinct flight indices (view < viewBudget).
    void RecordCullChain(smvk::ResourceManager& ctx,
                         smvk::RenderGraph& rg,
                         uint32_t view,
                         smvk::LogicalBufferHandle renderViewsLogical,
                         uint64_t renderViewsBDA,
                         uint32_t renderViewIndex,
                         const glm::vec3& camPos,
                         uint32_t cullFlags,
                         smvk::LogicalBufferHandle hizLogical = {},
                         uint64_t hizAddress = 0,
                         uint32_t hizInfo = 0,
                         uint64_t diagnosticFrame = 0) {
        if (!created || view >= viewBudget)
            return;
        // The cull + draw-build both read the prototype table's BDA (bounds/
        // distance for cull, index ranges for draw-build). An unseeded table
        // is a null-BDA bind — loud, not silent (the renderer seeds it once
        // per mesh-table change via SeedIndirect before any chain records).
        if (protoTableCount == 0 || protoTableBuffer.empty()) {
            std::fprintf(stderr,
                         "[Placement] RecordCullChain: prototype table not seeded "
                         "(SeedIndirect not called) - skipping the chain rather "
                         "than binding a null BDA\n");
            return;
        }
        if (Batched()) {
            CullTiles(ctx,
                      rg,
                      view,
                      renderViewsLogical,
                      renderViewsBDA,
                      renderViewIndex,
                      1,
                      camPos,
                      UINT32_MAX,
                      cullFlags | DistanceFadeFlag(),
                      true,
                      diagnosticFrame,
                      hizLogical,
                      hizAddress,
                      hizInfo);
            return;
        }
        // This flight's fence has signaled. Read only the sets marked at
        // submission, including slots which have since left the active window.
        if (diagnosticFrame) {
            uint64_t frame = 0, visible = 0, rejected = 0;
            uint64_t trees[4]{}, offered = 0, drawn = 0;
            bool complete = true;
            for (size_t i = view; i < vis.size(); i += viewBudget) {
                auto& vs = vis[i];
                if (!vs.diagnosticFrame)
                    continue;
                PlacementBinsGpu bins{};
                complete &= ctx.DownloadDataFromBuffer(vs.bins, &bins, sizeof(bins));
                visible += bins.total;
                rejected += bins.hizRejected;
                // The bins already came back for Hi-Z diagnostics. Weight
                // each prefix by the number of instances sharing the draw.
                if (canopy) {
                    for (uint32_t j = 0; j < std::min(protoTableCount, kPlacementCrownBins); ++j) {
                        const auto& r = seasonalCache[j];
                        const uint32_t tier = bins.crownTier[j];
                        if (!r.x || !bins.counts[j] || tier > 3 ||
                            r.w != protoSeedCache[j].indexCount)
                            continue;
                        const uint64_t count = bins.counts[j];
                        trees[tier] += count;
                        offered += count * (r.w / 3u);
                        drawn += count * (r[tier] / 3u);
                    }
                }
                frame = vs.diagnosticFrame;
                vs.diagnosticFrame = 0;
            }
            if (frame && complete)
                std::fprintf(stderr,
                             "[PlacementCull] frame=%llu visible=%llu hizRejected=%llu\n",
                             (unsigned long long)frame,
                             (unsigned long long)visible,
                             (unsigned long long)rejected);
            if (frame && complete && offered)
                std::fprintf(
                    stderr,
                    "[CanopyDraw] frame=%llu bare=%llu sheltered=%llu snow=%llu litter=%llu "
                    "triangles=%llu full=%llu\n",
                    (unsigned long long)frame,
                    (unsigned long long)trees[0],
                    (unsigned long long)trees[1],
                    (unsigned long long)trees[2],
                    (unsigned long long)trees[3],
                    (unsigned long long)drawn,
                    (unsigned long long)offered);
            if (diagnosticFrame % 60u == 0)
                cullFlags |= kPlacementCullDiagnostic;
        }
        for (size_t s = 0; s < active.size(); ++s) {
            const ActiveTile& at = active[s];
            if (!at.published || at.slot < 0)
                continue;
            PlacementVisibleSet& vs = vis[s * size_t(viewBudget) + size_t(view)];
            vs.diagnosticFrame = (cullFlags & kPlacementCullDiagnostic) ? diagnosticFrame : 0u;
            vs.ClearFrame(ctx); // the mask + bin atomics (per-frame zero)
            PlacementCullPush cullPush;
            // The ALIVE filter: the per-tile kill verdicts (flag2.y) when
            // the tile min-spaces — the cull drops constraint-killed
            // instances BEFORE the bins (the review's finding: the old
            // 0 here meant min-spacing rejections still reached the
            // indirect draws).
            const uint32_t aliveFlag = at.aliveBDA != 0 ? kPlacementCullAlive : 0u;
            FillCullPush(*layer,
                         pass.TileInstancesAddress(ctx, uint32_t(s)),
                         pass.TileCountAddress(ctx, uint32_t(s)),
                         vs.MaskAddress(ctx),
                         vs.BinsAddress(ctx),
                         at.aliveBDA,
                         renderViewsBDA,
                         renderViewIndex,
                         ctx.GetBufferDeviceAddress(protoTableBuffer),
                         protoTableCount,
                         camPos,
                         cullFlags | aliveFlag | CanopyLodFlag() | DistanceFadeFlag(),
                         cullPush);
            PlacementScatterVisPush scPush{};
            scPush.instances = pass.TileInstancesAddress(ctx, uint32_t(s));
            scPush.count = pass.TileCountAddress(ctx, uint32_t(s));
            scPush.mask = vs.MaskAddress(ctx);
            scPush.bins = vs.BinsAddress(ctx);
            scPush.visible = vs.VisibleAddress(ctx);
            scPush.protoCount = cullPush.protoCount;
            scPush.cullFlags = cullPush.cullFlags;
            scPush.camPos = cullPush.camPos;
            PlacementDrawBuildPush dbPush{};
            dbPush.bins = vs.BinsAddress(ctx);
            dbPush.indirect = vs.IndirectAddress(ctx);
            dbPush.protoTable = ctx.GetBufferDeviceAddress(protoTableBuffer);
            dbPush.protoCount = protoTableCount;

            smvk::RenderPass& cull = PlacementCullPrograms::AddCullPass(
                rg, pass, uint32_t(s), vs, at.aliveL, renderViewsLogical);
            if (ground[view].address) {
                smvk::BufferSyncRequest read{};
                read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                cull.AddBufferHint(ground[view].heightsL, read);
                cullPush.ground = RootAddress(view, s);
                cullPush.snowLine = ground[view].snowLine;
                cullPush.contactReach = ground[view].contactReach;
                cullPush.contactEye = ground[view].contactEye;
            }
            if (hizInfo && hizAddress && !hizLogical.empty()) {
                smvk::BufferSyncRequest read{};
                read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                cull.AddBufferHint(hizLogical, read);
                cullPush.hiz = hizAddress;
                cullPush.hizInfo = hizInfo;
            }
            CullFrame& cullFrame = rg.PassFrameData<CullFrame>(cull);
            cullFrame.program = &cullPrograms.cullProgram;
            cullFrame.push = cullPush;
            cullFrame.groups = pass.desc.maxInstancesPerTile;
            cull.SetRecordFn(&RecordCull);
            smvk::RenderPass& pre = PlacementCullPrograms::AddPrefixPass(rg, vs);
            PrefixFrame& preFrame = rg.PassFrameData<PrefixFrame>(pre);
            preFrame.program = &cullPrograms.prefixProgram;
            preFrame.push = cullPush;
            pre.SetRecordFn(&RecordPrefix);
            smvk::RenderPass& sc =
                PlacementCullPrograms::AddScatterVisPass(rg, pass, uint32_t(s), vs);
            ScatterVisFrame& scFrame = rg.PassFrameData<ScatterVisFrame>(sc);
            scFrame.program = &cullPrograms.scatterProgram;
            scFrame.push = scPush;
            scFrame.groups = pass.desc.maxInstancesPerTile;
            sc.SetRecordFn(&RecordScatterVis);
            smvk::RenderPass& db = PlacementCullPrograms::AddDrawBuildPass(rg, vs);
            DrawBuildFrame& dbFrame = rg.PassFrameData<DrawBuildFrame>(db);
            dbFrame.program = &cullPrograms.buildProgram;
            dbFrame.push = dbPush;
            db.SetRecordFn(&RecordDrawBuild);
            // The read-only proto table feeds both the cull (bounds/distance)
            // and the draw-build (index range) — hint the shared read.
            if (!protoTableLogical.empty()) {
                smvk::BufferSyncRequest protoRead{};
                protoRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                protoRead.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                cull.AddBufferHint(protoTableLogical, protoRead);
                db.AddBufferHint(protoTableLogical, protoRead);
            }
        }
    }
};

} // namespace tour
