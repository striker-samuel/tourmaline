// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// RendergraphContractTests: CPU-testable frame-renderer contracts.
// The 14k-line WorldRenderer + 11k-line Vulkan impl have no GPU unit tests;
// these pin the parts that are pure logic so refactors fail fast:
//
//   1. Overlay-scratch discipline: every VS tail push lives in bytes
//      192..256 of IRenderer::PushConstants and fits (filtered 48B at 192
//      — 32B base + the 16B VS-skin tail at 224, whose bytes the mesh tail
//      re-pushes: mutually exclusive legs — mesh tail 16B at 224, uvflat
//      16B at 192, placement 48B at 192).
//   2. Mesh eligibility: MeshDrawEligible truth table (opaque-only) —
//      the CPU partition feeds DrawMeshTasks exactly the
//      ranges the indexed loop skips (exactly-once).
//   3. GPU-driven culling is the only path (no kill switch, no legacy
//      CPU regime); RunConfig mesh default ON.
//   4. Filtered/motion tail prefix identity: FilteredVsPush's first 24B
//      (draws/renderViews/renderViewIndex at 192..216) match the motion
//      VS tail's reads (documented in gfx_types.h:348-359).
//
// Heavier coverage (barrier emission, cull-builder differentials) follows
// the test_gfxfilter.cpp pattern; headless goldens via
// tools/golden_capture.py (TOURMALINE_CAPTURE + --bench + PNG hash).

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>

#include "../engine/src/RHI/blas_build_batch.h"
#include "../engine/src/RHI/ray_texture_dependencies.h"
#include <Engine/App/RunConfig.h>
#include <Engine/Placement/placement_draw.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/WorldRenderer.h> // FrameUniforms + the §1.1 layer-table pack contract
#include <Engine/Renderer/gpu_scene_static.h>
#include <Engine/Renderer/ray_tracing_tlas_policy.h>
#include <Engine/Renderer/static_vertex_heap.h>
#include <Engine/Rendergraph/FrameContext.h>
#include <Engine/Rendergraph/rendergraph.h>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    if (++g_checks, cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

} // namespace

// 5. TopologicalSortUsages self-edge contracts (the review's finding):
// pass-dependency edges connect DISTINCT passes only. A single pass can
// declare the same PHYSICAL resource several times (two logical handles
// over one resolved buffer, aliased attachments) - PassUsage is a
// vector, nothing deduplicates it - and the old per-physical edge
// generation inserted src == i self-edges on every branch except image
// WAW, tripping the cycle fallback (the debug assert + a silent
// insertion-order sort). The core now combines each pass's declarations
// by physical resource (write wins) and guards every insert.
void TestTopoSortSelfEdges() {
    using smvk::PassUsage;
    // Fabricated PHYSICAL handles (Handle::Mint - the cook-only
    // fabricator; the sorter only reads index/gen, never a pool).
    const auto physBuf = smvk::BufferHandle::Mint(7, 1);
    const auto physImg = smvk::ImageHandle::Mint(9, 1);
    smvk::BufferSyncRequest bufRead{}, bufWrite{};
    bufRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
    bufWrite.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
    smvk::ImageSyncRequest imgRead{}, imgWrite{};
    imgRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
    imgWrite.barrierMasks.accessMask = smvk::AccessFlags::ColorAttachmentWrite;
    auto orderIsIdentity = [](const std::vector<size_t>& o) {
        for (size_t i = 0; i < o.size(); ++i)
            if (o[i] != i)
                return false;
        return true;
    };
    // All combinations of skipped HDR stages. Each emitted stage must
    // read the previous writer, even across a separate planar composite.
    {
        using View = smvk::LogicalImageViewHandle;
        const View views[]{View::Mint(1), View::Mint(2), View::Mint(3), View::Mint(4)};
        bool distinct = true, ordered = true;
        for (unsigned mask = 0; mask < 512; ++mask) {
            std::vector<PassUsage> chain;
            unsigned src = 2; // Main
            for (unsigned stage = 0; stage < 9; ++stage) {
                if (!(mask & (1u << stage)))
                    continue;
                unsigned dst = stage == 4 ? 3 : tour::PostHdrPair::Next(views[src], views[0]);
                distinct &= dst != src && (stage == 4 || dst < 2);
                auto& pass = chain.emplace_back();
                pass.images.emplace_back(smvk::ImageHandle::Mint(src + 1), imgRead);
                pass.images.emplace_back(smvk::ImageHandle::Mint(dst + 1), imgWrite);
                src = dst;
            }
            smvk::TopoSortScratch scratch;
            const auto& order = smvk::TopologicalSortUsages(chain, scratch);
            ordered &= !scratch.hadCycle && order.size() == chain.size() && orderIsIdentity(order);
        }
        Check(distinct, "post-hdr.never-overwrite-input");
        Check(ordered, "post-hdr.read-before-reuse");
    }
    // (a) the reviewer's exact scenario: buffer read + write of ONE
    // physical through two logical handles in a single pass, plus a
    // later reader (the pass-0 write must order before the pass-1
    // read - identity order, no cycle).
    {
        smvk::TopoSortScratch s;
        std::vector<PassUsage> u(2);
        u[0].buffers.emplace_back(physBuf, bufRead);  // logical A
        u[0].buffers.emplace_back(physBuf, bufWrite); // logical B, same physical
        u[1].buffers.emplace_back(physBuf, bufRead);
        const auto& order = smvk::TopologicalSortUsages(u, s);
        Check(!s.hadCycle, "topo.alias-buf-read-write-no-cycle");
        Check(order.size() == 2 && orderIsIdentity(order), "topo.alias-buf-order");
    }
    // (b) buffer write + write of one physical in one pass (the WAW
    // self-edge class).
    {
        smvk::TopoSortScratch s;
        std::vector<PassUsage> u(2);
        u[0].buffers.emplace_back(physBuf, bufWrite);
        u[0].buffers.emplace_back(physBuf, bufWrite);
        u[1].buffers.emplace_back(physBuf, bufRead);
        const auto& order = smvk::TopologicalSortUsages(u, s);
        Check(!s.hadCycle, "topo.alias-buf-write-write-no-cycle");
        Check(order.size() == 2 && orderIsIdentity(order), "topo.alias-buf-ww-order");
    }
    // (c) image read + write of one physical in one pass (the WAR
    // readers-loop class), plus a later writer + reader chain.
    {
        smvk::TopoSortScratch s;
        std::vector<PassUsage> u(3);
        u[0].images.emplace_back(physImg, imgRead);
        u[0].images.emplace_back(physImg, imgWrite);
        u[1].images.emplace_back(physImg, imgRead);
        u[2].images.emplace_back(physImg, imgWrite);
        const auto& order = smvk::TopologicalSortUsages(u, s);
        Check(!s.hadCycle, "topo.alias-img-read-write-no-cycle");
        Check(order.size() == 3 && orderIsIdentity(order), "topo.alias-img-order");
    }
    // (d) image write then read of one physical in one pass (the RAW
    // class).
    {
        smvk::TopoSortScratch s;
        std::vector<PassUsage> u(2);
        u[0].images.emplace_back(physImg, imgWrite);
        u[0].images.emplace_back(physImg, imgRead);
        u[1].images.emplace_back(physImg, imgRead);
        const auto& order = smvk::TopologicalSortUsages(u, s);
        Check(!s.hadCycle, "topo.alias-img-write-read-no-cycle");
        Check(order.size() == 2 && orderIsIdentity(order), "topo.alias-img-wr-order");
    }
    // (e) sanity: an ordinary write -> read chain across passes sorts
    // every pass, no cycle, writer first.
    {
        smvk::TopoSortScratch s;
        std::vector<PassUsage> u(3);
        u[1].buffers.emplace_back(physBuf, bufWrite);
        u[2].buffers.emplace_back(physBuf, bufRead);
        const auto& order = smvk::TopologicalSortUsages(u, s);
        Check(!s.hadCycle, "topo.chain-no-cycle");
        Check(order.size() == 3, "topo.chain-covers-all");
        // pass 1 (writer) before pass 2 (reader).
        size_t pos1 = SIZE_MAX, pos2 = SIZE_MAX;
        for (size_t i = 0; i < order.size(); ++i) {
            if (order[i] == 1)
                pos1 = i;
            if (order[i] == 2)
                pos2 = i;
        }
        Check(pos1 < pos2, "topo.chain-writer-first");
    }
    // (f) distinct physical resources in one pass: no false edges, the
    // insertion order stands.
    {
        smvk::TopoSortScratch s;
        std::vector<PassUsage> u(2);
        u[0].buffers.emplace_back(smvk::BufferHandle::Mint(1, 1), bufWrite);
        u[0].buffers.emplace_back(smvk::BufferHandle::Mint(2, 1), bufRead);
        u[1].buffers.emplace_back(smvk::BufferHandle::Mint(3, 1), bufRead);
        const auto& order = smvk::TopologicalSortUsages(u, s);
        Check(!s.hadCycle, "topo.distinct-no-cycle");
        Check(order.size() == 2 && orderIsIdentity(order), "topo.distinct-order");
    }
}

// 6. The (stage x access) pairing contract (the stranded-upload
// investigation's second defect): every access bit a barrier declares
// must be supported by at least one stage in the same barrier's stage
// mask. The engine-specific sharp edge: AllGraphics maps to the
// SHADER-stage union ONLY (never DRAW_INDIRECT), so IndirectCommandRead
// @ AllGraphics leaves the fixed-function indirect-command fetch
// unsynchronized - the renderer's rule is IndirectCommandRead @
// PipelineStageBit_DrawIndirect (the ingestion choke points assert it
// via AssertStageAccessSupported; these checks pin the DECISION TABLE
// the assert consults, CPU-testable in every build config).
void TestStageAccessContract() {
    const auto drawIndirect = smvk::SupportingStagesFor(smvk::AccessFlags::IndirectCommandRead);
    Check(drawIndirect == smvk::PipelineStageBit_DrawIndirect,
          "pair.indirect-requires-drawindirect");
    // THE hole itself: the shader-stage union supports nothing about the
    // indirect fetch (an AllGraphics pairing asserts in Debug builds).
    Check((smvk::PipelineStageBit_AllGraphics & drawIndirect) == 0,
          "pair.allgraphics-excludes-indirect");
    // The legal indirect pairings: DrawIndirect alone, or unioned with a
    // shader stage for the mesh-shader storage read of the same buffer
    // (GfxRenderer's Main-pass hint shape).
    Check((smvk::PipelineStageBit_DrawIndirect & drawIndirect) != 0,
          "pair.drawindirect-supports-indirect");
    Check(((smvk::PipelineStageBit_Mesh | smvk::PipelineStageBit_DrawIndirect) & drawIndirect) != 0,
          "pair.mesh-plus-drawindirect-supports-indirect");
    // IndexRead/VertexAttributeRead: the Vertex bit expands to
    // VERTEX_INPUT in the translators, so AllGraphics covers them (the
    // terrain/probeball hints are the shipped shape).
    const auto vtx = smvk::SupportingStagesFor(smvk::AccessFlags::IndexRead);
    Check((smvk::PipelineStageBit_AllGraphics & vtx) != 0, "pair.allgraphics-supports-indexread");
    Check((smvk::PipelineStageBit_Vertex &
           smvk::SupportingStagesFor(smvk::AccessFlags::VertexAttributeRead)) != 0,
          "pair.vertex-supports-vbattrib");
    // ShaderRead/Write: any shader/compute/RT stage (the broad union).
    const auto shader = smvk::SupportingStagesFor(smvk::AccessFlags::ShaderRead);
    Check((smvk::PipelineStageBit_All & shader) == shader, "pair.all-supports-shaderread");
    // Transfer + attachment classes.
    Check(smvk::SupportingStagesFor(smvk::AccessFlags::TransferWrite) ==
              smvk::PipelineStageBit_Transfer,
          "pair.transfer-requires-transfer-stage");
    Check((smvk::PipelineStageBit_Fragment &
           smvk::SupportingStagesFor(smvk::AccessFlags::ColorAttachmentWrite)) != 0,
          "pair.fragment-supports-colorattach");
    // Stage-agnostic / inexpressible bits skip validation (0 = no
    // engine stage set to check against).
    Check(smvk::SupportingStagesFor(smvk::AccessFlags::MemoryRead) == 0,
          "pair.memoryread-skips-validation");
    Check(smvk::SupportingStagesFor(smvk::AccessFlags::HostRead) == 0,
          "pair.hostread-not-expressible");
    // The assert's no-fire path (live in Debug test builds): a valid
    // hand-written union must pass silently.
    smvk::AssertStageAccessSupported(
        smvk::PipelineStageBit_Mesh | smvk::PipelineStageBit_DrawIndirect,
        smvk::AccessFlags::ShaderRead | smvk::AccessFlags::IndirectCommandRead,
        "RendergraphContractTests");
}

// 5. GI volume layer table (§1.1, docs/gi_volume_perf_investigation.md):
//    the per-volume layer pack is 10 slots (9 BC6H / 7 legacy + invalid
//    tail) over up to 8 volumes — 80 slots per set. The legacy [56]
//    FrameUniforms fields could not hold that (the sixth volume's tail
//    wrote past them); this pins the replacement capacity/stride contract
//    for BOTH sets, including the last legal index (79) the old arrays
//    could never reach.
void TestGiVolumeLayerTableContract() {
    using tour::FrameUniforms;
    using tour::GiVolumeLayerSlotIndex;
    using tour::kGiVolumeLayerInvalid;
    using tour::kGiVolumeLayerSlots;
    using tour::kGiVolumeLayerStride;
    using tour::kGiVolumeMaxVolumes;
    using tour::PackGiVolumeLayerSlots;

    // The capacity contract itself: 8 volumes x the 10-slot stride.
    Check(kGiVolumeLayerStride == 10, "givoltbl.stride-10");
    Check(kGiVolumeMaxVolumes == 8, "givoltbl.volumes-8");
    Check(kGiVolumeLayerSlots == 80, "givoltbl.slots-80");
    // The last legal slot the shader can compute (volume 7, layer 9) —
    // the exact index the legacy [56] arrays truncated.
    Check(GiVolumeLayerSlotIndex(7, 9) == 79, "givoltbl.last-legal-index-79");
    Check(GiVolumeLayerSlotIndex(0, 0) == 0, "givoltbl.first-index-0");
    // The tables actually carry the capacity (the reserved [56] fields
    // stay declared for ABI stability; only these are indexed).
    Check(sizeof(FrameUniforms::giVolumeLayerTable) == 80 * sizeof(uint32_t),
          "givoltbl.table-bytes-320");
    Check(sizeof(FrameUniforms::giVolumeLayerTableB) == 80 * sizeof(uint32_t),
          "givoltbl.b-table-bytes-320");

    // Deterministic pack over every volume count that matters: below the
    // old 56-slot horizon, exactly at the overflow start (volume 5's tail
    // reaches slot 56), and the full 8-volume pack. Both formats.
    for (const uint32_t count : {0u, 1u, 5u, 6u, 8u}) {
        uint32_t tableA[kGiVolumeLayerSlots];
        uint32_t tableB[kGiVolumeLayerSlots];
        for (uint32_t& slot : tableA)
            slot = 0xAAAAAAAAu;
        for (uint32_t& slot : tableB)
            slot = 0xAAAAAAAAu;
        for (const uint32_t format : {0u, 1u}) {
            const uint32_t layerCount = format ? 9u : 7u;
            for (uint32_t v = 0; v < count; ++v) {
                uint32_t slots[10];
                for (uint32_t t = 0; t < layerCount; ++t)
                    slots[t] = 0x1000u + v * 16u + t; // distinct per volume+layer
                PackGiVolumeLayerSlots(tableA, v, slots, layerCount);
                PackGiVolumeLayerSlots(tableB, v, slots, layerCount);
            }
            char name[96];
            // Valid layers land verbatim; the tail invalidates; volumes
            // beyond the count keep whatever invalidation the caller
            // seeded (the population clears whole tables first).
            bool ok = true;
            for (uint32_t v = 0; v < count && ok; ++v) {
                for (uint32_t t = 0; t < layerCount; ++t)
                    ok = ok && tableA[GiVolumeLayerSlotIndex(v, t)] == 0x1000u + v * 16u + t &&
                         tableB[GiVolumeLayerSlotIndex(v, t)] == 0x1000u + v * 16u + t;
                for (uint32_t t = layerCount; t < kGiVolumeLayerStride; ++t)
                    ok = ok && tableA[GiVolumeLayerSlotIndex(v, t)] == kGiVolumeLayerInvalid &&
                         tableB[GiVolumeLayerSlotIndex(v, t)] == kGiVolumeLayerInvalid;
            }
            std::snprintf(name, sizeof(name), "givoltbl.pack-%u-vols-fmt%u", count, format);
            Check(ok, name);
            if (count > 0) {
                // The last volume's last LEGAL layer index is in-bounds
                // and was written (the §1.1 regression: index 79 at 8).
                const uint32_t last = GiVolumeLayerSlotIndex(count - 1, layerCount - 1);
                std::snprintf(name, sizeof(name), "givoltbl.last-written-%u-fmt%u", count, format);
                Check(last < kGiVolumeLayerSlots && tableA[last] != kGiVolumeLayerInvalid &&
                          tableB[last] != kGiVolumeLayerInvalid,
                      name);
            }
        }
        // The volume that previously overflowed: volume 5's block (50..59)
        // lives INSIDE the new table — slot 56 is a table member now, not
        // a write past the array into whatever field followed it.
        Check(tableA[56] == (count > 5 ? 0x1000u + 5 * 16u + 6u : 0xAAAAAAAAu),
              "givoltbl.overrun-slot-56-contained");
    }
}

int main() {
    using PC = tour::IRenderer::PushConstants;
    constexpr size_t kScratchStart = 192;
    constexpr size_t kScratchEnd = 256;

    {
        tour::AppFrameContext fc{};
        Check(fc.DepthLoad() == smvk::AttachmentLoadOp::Clear,
              "contract.unprimed-main-clears-depth");
        const auto unlit = tour::WorldRendererConfig::All().UnlitEditing(false);
        Check(fc.MainWritesOpaqueDepth(false, unlit.forwardPlusPrepass) &&
                  fc.MainWritesOpaqueDepth(false, true),
              "contract.unprimed-main-writes-opaque-depth");
        fc.gpuSceneDepthPrimed = true;
        Check(fc.DepthLoad() == smvk::AttachmentLoadOp::Load, "contract.gpu-scene-primes-depth");
        fc.gpuSceneDepthPrimed = false;
        fc.seedDepthPrimed = true;
        Check(fc.DepthLoad() == smvk::AttachmentLoadOp::Load,
              "contract.primary-prepass-loads-depth");
        Check(!fc.MainWritesOpaqueDepth(false, true) && fc.MainWritesOpaqueDepth(true, true) &&
                  fc.MainWritesOpaqueDepth(false, unlit.forwardPlusPrepass),
              "contract.read-only-main-requires-single-sample-prepass");
        Check(!fc.GbufferPrimed(), "contract.depth-only-seed-clears-receivers");
        fc.terrainGbufferPrimed = true;
        Check(fc.GbufferPrimed() && !fc.gpuSceneDepthPrimed,
              "contract.terrain-loads-receivers-without-skipping-mesh-depth");
        fc.gpuSceneDepthPrimed = true;
        fc.terrainGbufferPrimed = false;
        Check(fc.GbufferPrimed(), "contract.mesh-seed-preserves-receivers");
    }

    // 1. Overlay-scratch discipline.
    Check(tour::kFilteredVsPushOffset == kScratchStart, "contract.filtered-offset-192");
    Check(sizeof(tour::FilteredVsPush) == 48, "contract.filtered-size-48");
    Check(tour::kFilteredVsPushOffset + sizeof(tour::FilteredVsPush) <= kScratchEnd,
          "contract.filtered-fits-scratch");
    Check(tour::kPlacementVsPushOffset == kScratchStart, "contract.placement-offset-192");
    Check(sizeof(tour::PlacementVsPush) == 48, "contract.placement-size-48");
    Check(tour::kPlacementVsPushOffset + offsetof(tour::PlacementVsPush, ground) == 224 &&
              tour::kPlacementVsPushOffset + offsetof(tour::PlacementVsPush, contacts) == 232,
          "contract.placement-ground-and-snow-contact-offsets");
    const smvk::cortao::CortaoComposePush ambient{};
    Check(sizeof(ambient) == 24 && offsetof(smvk::cortao::CortaoComposePush, intensity) == 12 &&
              ambient.envSpecIndex == UINT32_MAX && !ambient.reserved,
          "contract.cortao-hdr-only-default");
    {
        namespace ao = smvk::cortao;
        // Slot recycling after a render-scale change can make mip order
        // sparse, descending, or both. Slot zero is also a valid binding.
        ao::CortaoPrepassPush push{};
        std::array<uint32_t, ao::kMaxMips> views{91, 404, 0, 3, 10, 8, UINT32_MAX, UINT32_MAX};
        Check(push.SetMipViews(views, 6) && push.mipCount == 6 && push.packedMipIndices == views,
              "contract.cortao-sparse-mip-slots");
        Check(!push.SetMipViews(views, 7) && !push.SetMipViews(views, 0) &&
                  !push.SetMipViews(views, ao::kMaxMips + 1),
              "contract.cortao-reject-incomplete-chain");
        for (uint32_t n : {1u, 16u, 17u, 1058u, 1411u, 1839u, 1921u, 2452u})
            Check(ao::FilterGroups(n) * 16 >= n && (ao::FilterGroups(n) - 1) * 16 < n,
                  "contract.cortao-filter-covers-odd-tail");
    }
    const std::string ao = "test.frag.hlsl.spv";
    Check(tour::AoComposeShaders::Path(ao, 0) == "test.frag.hlsl.hdr.spv" &&
              tour::AoComposeShaders::Path(ao, 1) == "test.frag.hlsl.spec.spv" &&
              tour::AoComposeShaders::Path(ao, 2) == ao,
          "contract.ao-compose-output-signatures");
    Check(tour::kPlacementVsPushOffset + sizeof(tour::PlacementVsPush) <= kScratchEnd,
          "contract.placement-fits-scratch");
    // The filtered MOTION pass's prev-model tail owns the LAST scratch
    // word (240..256 — vsPrevDeformed spans 240..248, which is why the
    // direct legs' per-draw userdata at 244 can never leak into it: the
    // motion pass pushes this tail before its draws, a different
    // pipeline's full-word overlay). Pin the claim (docs/
    // shader_library_design.md Phase A's scratch census).
    Check(tour::kFilteredMotionPrevTailOffset == 240, "contract.motionprev-offset-240");
    Check(tour::kFilteredMotionPrevTailOffset + sizeof(tour::FilteredMotionPrevTail) == kScratchEnd,
          "contract.motionprev-ends-scratch");
    // The GPU draw-record ABI (C++ Draw == HLSL GfxDraw, 112B since the
    // userdata word + stride pads landed — the design's documented
    // 96->112 growth; the upload/build/cull math all derive from
    // sizeof, so this pin is the test-side guard of the whole ring).
    Check(sizeof(tour::Draw) == 112, "contract.draw-stride-112");
    // The direct legs' per-draw scratch pair: dither flag at 240
    // (padEnd_[0]) + resolved material userdata at 244 (padEnd_[1]).
    Check(offsetof(PC, padEnd_) == 240, "contract.padend-240");
    {
        const PC pcPin{};
        Check(sizeof(pcPin.padEnd_) == 16, "contract.padend-spans-tail");
    }

    // 2. Mesh eligibility truth table.
    Check(tour::MeshDrawEligible(tour::DrawSetBit_Opaque, 0), "contract.mesh-opaque");
    Check(!tour::MeshDrawEligible(tour::DrawSetBit_Masked, 0), "contract.mesh-masked-excluded");
    Check(!tour::MeshDrawEligible(0, 0), "contract.mesh-empty-set-excluded");

    // 3. GPU-driven culling is the only path (no kill switch, no legacy
    // CPU regime — the chain always runs; TOURMALINE_GFX_GPU_CULL is an
    // unknown var now).
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        const char* mesh = std::getenv("TOURMALINE_MESH");
        const bool expectMesh = !(mesh && std::string(mesh) == "0");
        Check((!c.meshSet && c.mesh) || (c.mesh == expectMesh),
              "contract.runconfig-mesh-default-on");
    }

    // 4. Filtered/motion tail prefix identity (192..216 shared).
    Check(offsetof(tour::FilteredVsPush, draws) == 0, "contract.tail-draws-0");
    Check(offsetof(tour::FilteredVsPush, renderViews) == 8, "contract.tail-renderviews-8");
    Check(offsetof(tour::FilteredVsPush, renderViewIndex) == 16, "contract.tail-viewindex-16");
    // reservedLmXforms still rides bytes 216..224 (lightmaps retired) the
    // motion VS overwrites with its FrameUniforms BDA — same offset.
    Check(offsetof(tour::FilteredVsPush, reservedLmXforms) == 24, "contract.tail-lmxforms-24");

    // Scratch invariant anchor: shared fields end exactly at 192.
    Check(offsetof(PC, prevModel) == kScratchStart, "contract.scratch-starts-192");
    Check(sizeof(PC) == kScratchEnd, "contract.push-ends-256");

    // Frame-pass presets remain GPU-independent and preserve their legacy
    // combinations while configuration instances remain independent.
    {
        const auto all = tour::WorldRendererConfig::All();
        const auto minimal = tour::WorldRendererConfig::Minimal();
        const auto filtered = tour::WorldRendererConfig::FilterOnly();
        Check(all.directionalShadows && all.bloom && all.tonemap && all.gfxFilter,
              "contract.framepass-all-defaults");
        Check(!minimal.directionalShadows && !minimal.gfxFilter && !minimal.bloom &&
                  minimal.tonemap,
              "contract.framepass-minimal-tonemap");
        Check(filtered.forwardPlusPrepass && filtered.gfxFilter && !filtered.forwardPlusCull &&
                  !filtered.motionVectors && !filtered.bloom && filtered.tonemap,
              "contract.framepass-filteronly");
        auto attached = all;
        attached.terrain = true;
        attached.ui = false;
        // MatCap shares the no-lighting plan and the contact visibility
        // word. Its angle, slope exaggeration and finish match terrain.frag.
        tour::TerrainMatCap clay;
        const uint32_t packed = clay.Pack();
        Check(uint32_t(tour::TerrainChannelView::MatCap) == 5 && (packed & 255) < 128 &&
                  ((packed >> 8) & 255) > 128 && (packed >> 16) == 90,
              "contract.matcap-top-left-gain");
        clay.finish = tour::TerrainMatCap::Finish::Terracotta;
        clay.angle = 90.f;
        clay.relief = 12.f;
        const uint32_t side = clay.Pack();
        Check((side & 255) == 255 && ((side >> 16) & 255) == 240 && (side >> 24) == 2,
              "contract.matcap-rotation-gain-clamp");
        const auto edit = attached.UnlitEditing(false);
        auto litEditor = attached;
        litEditor.msaa = false;
        litEditor.meshletSampleCull = true;
        Check(litEditor.motionVectors && litEditor.forwardPlusPrepass &&
                  litEditor.TestMeshletSamples(false) && !litEditor.TestMeshletSamples(true),
              "contract.editor-sample-cull-shared-single-sample-fill");
        auto multi = edit;
        multi.msaa = true;
        Check(edit.TestMeshletSamples(false) &&
                  attached.UnlitEditing(true).TestMeshletSamples(false) &&
                  !edit.TestMeshletSamples(true) && !multi.TestMeshletSamples(false) &&
                  !attached.TestMeshletSamples(false) &&
                  !tour::WorldRendererConfig::Minimal().TestMeshletSamples(false),
              "contract.editor-sample-cull-single-sample-fill-only");
        Check(edit.terrain && edit.gfxFilter && edit.gfxMesh && edit.tonemap && !edit.ui &&
                  !edit.directionalShadows && !edit.spotShadows && !edit.forwardPlusCull &&
                  !edit.motionVectors && !edit.dof && !edit.volumetric && !edit.ssr &&
                  !edit.terrainDetail && !edit.proceduralPlacement && !edit.particles,
              "contract.unlit-editing-keeps-ground-without-lighting");
        Check(attached.UnlitEditing(true).proceduralPlacement && attached.directionalShadows &&
                  attached.motionVectors && attached.terrainDetail,
              "contract.unlit-editing-preserves-lit-settings");
        auto modified = tour::WorldRendererConfig::Minimal();
        modified.bloom = true;
        Check(!tour::WorldRendererConfig::Minimal().bloom && tour::WorldRendererConfig::All().bloom,
              "contract.framepass-presets-independent");
    }

    // All legacy frame-pass toggles retain explicit off defaults; toggling
    // a local config cannot mutate a fresh preset (CPU-only policy test).
    {
        const auto minimal = tour::WorldRendererConfig::Minimal();
        Check(!minimal.spotShadows && !minimal.forwardPlusCull && !minimal.gfxMesh &&
                  !minimal.filteredMotion && !minimal.dof && !minimal.ssr && !minimal.ssao &&
                  !minimal.ssgiDiffuse && !minimal.deferredShadows && !minimal.particles &&
                  !minimal.terrain && !minimal.ui,
              "contract.framepass-minimal-optional-passes-off");
        const auto filtered = tour::WorldRendererConfig::FilterOnly();
        Check(filtered.forwardPlusPrepass && filtered.gfxFilter && !filtered.gfxMesh &&
                  !filtered.spotShadows && !filtered.particles && filtered.tonemap,
              "contract.framepass-filteronly-stage-gates");
        Check(tour::WorldRendererConfig::All().terrain == false &&
                  tour::WorldRendererConfig::All().gfxMesh == true,
              "contract.framepass-default-optin-parity");
    }

    // 5. The sorter's self-edge contracts.
    TestTopoSortSelfEdges();

    // 6. The (stage x access) pairing contract.
    TestStageAccessContract();

    // 7. The GI volume layer table capacity/pack contract (§1.1).
    TestGiVolumeLayerTableContract();

    // 8. Hardware ray-query RHI input and opt-in defaults (CPU-only).
    // The backend consumes exactly one 3x4 row-major VkTransformMatrixKHR,
    // and the world shader reuses the existing 56-byte contact push block.
    Check(sizeof(smvk::RayTracingInstance) == 112, "contract.rt-instance-size");
    Check(offsetof(smvk::RayTracingInstance, transform) == 16,
          "contract.rt-instance-transform-offset");
    Check(offsetof(smvk::RayTracingInstance, opacityMode) == 64, "contract.omm-input-offset");
    Check(smvk::RayTracingInstance{}.opacityMode == 0, "contract.omm-default-opaque");
    Check(smvk::RayTracingInstance{}.opacityTextureIndex == UINT32_MAX,
          "contract.omm-no-texture-default");
    {
        const tour::RenderQualityConfig q{};
        Check(!q.rayTracedSunShadowsEnabled, "contract.rt-shadow-default-off");
        Check(q.opacityMicromapsEnabled, "contract.omm-default-on-within-rt");
        Check(q.rayTracedSunShadowDistance == 200.0f, "contract.rt-shadow-max-distance-default");
        Check(q.rayTracedSunShadowResolutionDivisor == 2, "contract.rt-shadow-default-half-res");
    }
    Check(sizeof(smvk::ContactShadowPush) == 56, "contract.rt-shadow-reuses-contact-abi");

    // Vulkan's level-2 bird-curve maps each of the 16 subtriangles to a
    // UNIQUE index, but does not use row-major order. This independently
    // checks the OMM bake shader's mapping against the Khronos reference.
    {
        auto spreadBits = [](uint32_t x) {
            x = (x | (x << 8u)) & 0x00ff00ffu;
            x = (x | (x << 4u)) & 0x0f0f0f0fu;
            x = (x | (x << 2u)) & 0x33333333u;
            x = (x | (x << 1u)) & 0x55555555u;
            return x;
        };
        auto birdIndex = [spreadBits](float u, float v) {
            const uint32_t levelScale = 4u;
            const float fu = u * float(levelScale);
            const float fv = v * float(levelScale);
            uint32_t iu = uint32_t(fu);
            uint32_t iv = uint32_t(fv);
            const float uf = fu - float(iu);
            const float vf = fv - float(iv);
            if (iu >= levelScale)
                iu = levelScale - 1u;
            if (iv >= levelScale)
                iv = levelScale - 1u;
            const uint32_t iuv = iu + iv;
            if (iuv >= levelScale)
                iu -= iuv - levelScale + 1u;
            uint32_t iw = ~(iu + iv);
            if (uf + vf >= 1.0f && iuv < levelScale - 1u)
                --iw;
            uint32_t b0 = ~(iu ^ iw) & (levelScale - 1u);
            const uint32_t t = (iu ^ iv) & b0;
            uint32_t f = t;
            f ^= f >> 1u;
            f ^= f >> 2u;
            f ^= f >> 4u;
            f ^= f >> 8u;
            const uint32_t b1 = ((f ^ iu) & ~b0) | t;
            return spreadBits(b0) | (spreadBits(b1) << 1u);
        };
        constexpr std::array<uint32_t, 16> expected{
            {0u, 1u, 2u, 7u, 8u, 9u, 10u, 3u, 4u, 5u, 6u, 11u, 14u, 13u, 12u, 15u}};
        uint32_t visited = 0u;
        uint32_t order = 0u;
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x + y < 4u; ++x) {
                for (uint32_t inverted = 0u; inverted < 2u; ++inverted) {
                    if (inverted != 0u && x + y >= 3u)
                        continue;
                    const float offset = inverted ? (2.0f / 3.0f) : (1.0f / 3.0f);
                    const uint32_t idx =
                        birdIndex((float(x) + offset) * 0.25f, (float(y) + offset) * 0.25f);
                    Check(idx < 16u && idx == expected[order], "contract.omm-bird-order");
                    if (idx < 16u)
                        visited |= (1u << idx);
                    ++order;
                }
            }
        }
        Check(order == 16u && visited == 0xffffu, "contract.omm-bird-bijection");
    }

    // RT cache identity: exact or contained static heap ranges reuse their
    // allocation token; a recycled offset or heap reset never does.
    {
        smvk::StaticHeapArena arena(128);
        uint64_t offset = 0, otherOffset = 0;
        const auto first = arena.Allocate(32, 1, offset);
        const auto other = arena.Allocate(16, 1, otherOffset);
        auto snapshot = arena.SnapshotAllocations();
        Check(first != 0 && other != 0, "contract.rt-alloc-live");
        Check(smvk::StaticHeapArena::FindAllocation(snapshot, offset, 32) == first,
              "contract.rt-alloc-exact");
        Check(smvk::StaticHeapArena::FindAllocation(snapshot, offset + 4, 8) == first,
              "contract.rt-alloc-contained");
        Check(smvk::StaticHeapArena::FindAllocation(snapshot, offset + 28, 8) == 0,
              "contract.rt-alloc-spanning");
        Check(smvk::StaticHeapArena::FindAllocation(snapshot, offset, 0) == 0,
              "contract.rt-alloc-empty");
        arena.Free(first);
        snapshot = arena.SnapshotAllocations();
        Check(smvk::StaticHeapArena::FindAllocation(snapshot, offset, 32) == 0,
              "contract.rt-alloc-retired");
        uint64_t recycledOffset = 0;
        const auto recycled = arena.Allocate(32, 1, recycledOffset);
        snapshot = arena.SnapshotAllocations();
        Check(recycledOffset == offset && recycled != 0 && recycled != first &&
                  smvk::StaticHeapArena::FindAllocation(snapshot, offset, 32) == recycled,
              "contract.rt-alloc-recycled-offset");
        Check(smvk::StaticHeapArena::FindAllocation(snapshot, otherOffset, 16) == other,
              "contract.rt-alloc-unrelated-stable");
        arena.Initialize(128);
        const auto reset = arena.Allocate(32, 1, recycledOffset);
        Check(reset != 0 && reset != recycled && reset != first,
              "contract.rt-alloc-reset-identity");
    }

    // A single batched build has no internal ordering. Scratch must fit
    // including padding, and a failed append leaves the current batch live.
    {
        smvk::detail::BlasBuildBatch batch{1024, 256};
        uint64_t offset = UINT64_MAX;
        Check(batch.append(257, offset) && offset == 0, "contract.blas-first-slot");
        Check(!batch.append(513, offset) && batch.used == 257 && batch.count == 1,
              "contract.blas-padding-overflow");
        Check(batch.append(512, offset) && offset == 512 && batch.used == 1024,
              "contract.blas-exact-fit");
        Check(!batch.append(1, offset) && batch.count == 2, "contract.blas-capacity");
        batch.reset();
        Check(!batch.append(1025, offset) && batch.append(1024, offset) && offset == 0,
              "contract.blas-full-buffer-after-barrier");
        batch.reset();
        bool fits = true;
        for (uint32_t i = 0; i < batch.MaxBuilds; ++i)
            fits &= batch.append(0, offset) && offset == 0;
        Check(fits && !batch.append(0, offset) && batch.count == batch.MaxBuilds,
              "contract.blas-max-builds");
        smvk::detail::BlasBuildBatch large{UINT64_MAX, 512};
        Check(large.append(UINT64_MAX - 2, offset) && !large.append(1, offset),
              "contract.blas-no-offset-wrap");
    }

    // A view change can replace many unrelated images. Only descriptors
    // consumed by the ray scene require invalidation.
    {
        smvk::detail::RayTextureDependencies inputs;
        smvk::RayTracingInstance hit{};
        hit.opacityTextureIndex = 42;
        hit.pbr[2] = 1.f;
        hit.pbr[3] = float((smvk::limits::MaxTextures << 2) | 3);
        inputs.include(hit);
        Check(!inputs.invalidates(42, false), "contract.rt-opaque-ignores-alpha");
        Check(inputs.invalidates(0, false) && !inputs.invalidates(0, true),
              "contract.rt-base-color-identity-only");
        const auto last = smvk::limits::MaxTextures - 1;
        Check(inputs.invalidates(last, false) && !inputs.invalidates(last, true),
              "contract.rt-metallic-identity-only");
        hit.opacityMode = 1;
        inputs.include(hit);
        Check(inputs.invalidates(42, true) && inputs.invalidates(42, false),
              "contract.rt-opacity-mip-and-identity");
        Check(!inputs.invalidates(17, true) && !inputs.invalidates(17, false),
              "contract.rt-unrelated-binding");
        Check(inputs.invalidates(UINT32_MAX, false), "contract.rt-unknown-slot-conservative");
        inputs = {};
        inputs.include({});
        Check(!inputs.invalidates(0, false) && !inputs.invalidates(42, true) &&
                  !inputs.invalidates(last, false),
              "contract.rt-no-stale-slots");
    }

    // TLAS maintenance uses observed transforms, not authored mobility.
    {
        using Reason = smvk::TlasMaintenanceReason;
        smvk::TlasMaintenanceState state;
        smvk::TlasLayout before;
        smvk::TlasGeometryIdentity key{};
        key[8] = 1;
        key[9] = 2;
        before.geometry = {key};
        before.blasForInstance = {0, 0};
        before.transforms.resize(2);
        auto after = before;
        after.transforms[0][3] = 10.0f;
        Check(state.Plan(before, after, false, true).reason == Reason::Initial,
              "contract.tlas-initial-build");
        smvk::TlasMaintenanceState other;
        Check(other.PlanMotion({}, after.transforms).reason == Reason::Initial,
              "contract.tlas-first-use-builds-slot");
        Check(other.PlanMotion(before.transforms, after.transforms).moved == 1 &&
                  other.PlanMotion(after.transforms, after.transforms).moved == 0,
              "contract.tlas-retired-slot-catches-final-pose");
        smvk::RayTracingInstance base{}, moved{};
        moved.transform[3] = 4;
        Check(smvk::SameRayTracingSurface(base, moved), "contract.tlas-only-motion");
        moved.opacityCutoff = .25f;
        Check(!smvk::SameRayTracingSurface(base, moved), "contract.tlas-omm-changed");
        moved = base;
        moved.pbr[2] = 42;
        Check(!smvk::SameRayTracingSurface(base, moved), "contract.tlas-texture-changed");
        moved = base;
        moved.albedoEmissive[3] = 2;
        Check(!smvk::SameRayTracingSurface(base, moved), "contract.tlas-emission-changed");
        auto plan = state.Plan(before, after, true, true);
        Check(plan.Refit() && plan.moved == 1, "contract.tlas-observed-move");
        Check(state.Plan(before, after, true, false).reason == Reason::Invalidated,
              "contract.tlas-explicit-invalidation");
        state.Commit(plan);
        Check(state.motionRefits == 1 && state.movedSinceBuild == 1, "contract.tlas-commit-refit");
        auto materialOnly = state.Plan(after, after, true, true);
        state.Commit(materialOnly);
        Check(materialOnly.Refit() && materialOnly.moved == 0 && state.motionRefits == 1,
              "contract.tlas-material-only-no-motion-debt");
        auto added = after;
        added.transforms.push_back({});
        added.blasForInstance.push_back(0);
        Check(state.Plan(after, added, true, true).reason == Reason::LayoutChanged,
              "contract.tlas-add-instance-rebuild");
        auto recycled = after;
        recycled.geometry[0][8] = 3;
        Check(state.Plan(after, recycled, true, true).reason == Reason::LayoutChanged,
              "contract.tlas-recycled-allocation-rebuild");
        auto unknown = after;
        unknown.geometry[0][8] = 0;
        Check(state.Plan(unknown, unknown, true, true).reason == Reason::LayoutChanged,
              "contract.tlas-unknown-allocation-rebuild");
        auto reordered = after;
        reordered.geometry.push_back(recycled.geometry[0]);
        reordered.blasForInstance[1] = 1;
        auto swapped = reordered;
        swapped.blasForInstance = {1, 0};
        Check(state.Plan(reordered, swapped, true, true).reason == Reason::LayoutChanged,
              "contract.tlas-instance-reference-order");
        auto masked = after;
        masked.hasMasked = true;
        auto maskedMove = masked;
        maskedMove.transforms[1][0] = 2.0f;
        Check(state.Plan(masked, maskedMove, true, true).Refit(),
              "contract.tlas-masked-stable-revision");
        ++maskedMove.textureRevision;
        Check(state.Plan(masked, maskedMove, true, true).reason == Reason::TextureChanged,
              "contract.tlas-masked-texture-invalidation");
        state.motionRefits = smvk::TlasMaintenanceState::kMaxMotionRefits;
        Check(state.Plan(before, after, true, true).reason == Reason::Rebalance,
              "contract.tlas-periodic-rebalance");
        state.motionRefits = 0;
        state.movedSinceBuild = 2 * smvk::TlasMaintenanceState::kMaxPopulationSweeps;
        plan = state.Plan(before, after, true, true);
        Check(plan.reason == Reason::Rebalance, "contract.tlas-motion-budget-rebalance");
        state.Commit(plan);
        Check(state.motionRefits == 0 && state.movedSinceBuild == 0,
              "contract.tlas-rebalance-reset");
    }

    // 9. MRT blend-state contract: the material's color blend applies to the
    // COLOR target (index 0) only. The aux MRT exports (aoTerm/envSpec and
    // any secondary data target) are data exports for the AO/SSR compose and
    // must overwrite, never accumulate. This pins the fix that stopped
    // additive materials from accumulating across overlapping fragments on
    // the diagnostic envSpec export (its known-value round-trip read back Nx
    // the written value).
    {
        // Opaque: nothing blends.
        const smvk::BlendSettings opaque = smvk::BlendSettings::Opaque();
        Check(!opaque.blendState.AttachmentBlendEnabled(0), "contract.blend-opaque-color-off");
        Check(!opaque.blendState.AttachmentBlendEnabled(1), "contract.blend-opaque-aux-off");
        Check(!opaque.blendState.AttachmentBlendEnabled(2), "contract.blend-opaque-envspec-off");
        // Additive / alpha-blend materials: color blends, aux data targets never do.
        for (const smvk::BlendSettings& b : {smvk::BlendSettings::Add(),
                                             smvk::BlendSettings::AlphaBlend(),
                                             smvk::BlendSettings::Mixed()}) {
            Check(b.blendState.AttachmentBlendEnabled(0), "contract.blend-material-color-on");
            Check(!b.blendState.AttachmentBlendEnabled(1), "contract.blend-material-aoTerm-off");
            Check(!b.blendState.AttachmentBlendEnabled(2), "contract.blend-material-envSpec-off");
            Check(!b.blendState.AttachmentBlendEnabled(3), "contract.blend-material-aux3-off");
        }
    }

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
