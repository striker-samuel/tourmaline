// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
//
// PlacementGpuTests: the DEVICE half of the placement system's Phase-0
// safety baseline (the PR01 acceptance) — a real (hidden-window) Vulkan
// context driving the actual scatter kernels through the rendergraph,
// with blocking readbacks proving:
//
//   * the GRID kernel (::tour::PlacementTilePush) produces the EXACT accepted
//     multiset the CPU oracle (::tour::EvaluateTile) produces for its supported
//     program shape (single Const) — stable IDs, candidate indexes,
//     positions, prototypes: the on-device hash bit-parity the old
//     algorithm-parity test deferred ("HLSL-vs-C++ hash bit-parity
//     itself needs on-device readback");
//   * the MESH + HEIGHTFIELD scatter kernels (::tour::PlacementScatterPush +
//     device-side ::tour::PlacementDomainParams) match the same oracle;
//   * the CAPACITY GUARD: a deliberately tiny capacity under full
//     density overflows — the raw count grows past capacity, the
//     overflow counter reports every dropped accepted candidate, the
//     readback clamps to capacity, and nothing outside the buffer is
//     touched (the survivors are a subset of the oracle's multiset);
//   * the CONSTRAINT trio (build/elect/kill) survives exactly the
//     instances the CPU ::tour::ApplyMinDistance keeps (the bounded-volume grid
//     path, same ::tour::ConstraintVolumeForLayer inputs).
//
// CPU-side contracts (the oracle itself, layout ABI, params fill) live
// in PlacementTests; this test covers the GPU dispatch + readback path
// only. Bootstrap mirrors test_world_fields_gpu.cpp (RM needs a
// surface-based window); compute execution needs a Swapchain frame
// (AcquireFramebuffer -> Execute -> EndAndPresent), the 03_fuzz
// precedent. CI-excluded like world_fields_gpu_tests (hosted runners
// lack a display/ICD); plain local ctest runs it on a real GPU.

#include <Engine/Renderer/spirv_reflection.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/glm.hpp>

#include <SDL3/SDL.h>
#include <volk.h>

#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/pak.h>
#include <Engine/Placement/baked_placement_runtime.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Placement/placement_domain.h>
#include <Engine/Placement/placement_draw.h>
#include <Engine/Placement/placement_eval.h>
#include <Engine/Placement/placement_gpu.h>
#include <Engine/Placement/placement_prototype.h>
#include <Engine/Placement/placement_replay.h>
#include <Engine/Placement/placement_tile.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/RHI/swapchain.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Rendergraph/meshparticles.h>
#include <Engine/Rendergraph/particles.h>
#include <Engine/Rendergraph/placement_pass.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/Rendergraph/terrain_pack.h>
#include <Engine/Scene/water_settings.h>
#include <Engine/WorldPartition/EcotopeCollections.h>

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

using namespace tour;

// Per-flight frame slots + non-capturing record functions for the GPU parity
// dispatches (static compiled ABI).
struct PlacementEvalFrame {
    ::tour::PlacementPass* pass = nullptr;
    ::tour::PlacementTilePush push{};
};
void RecordPlacementEval(smvk::CommandBuffer& cmd,
                         const smvk::FrameContext& fc,
                         const smvk::PassData& pd) {
    const PlacementEvalFrame& f = fc.rg->FrameData().Get<PlacementEvalFrame>(pd.frameSlot);
    f.pass->PushAndDispatch(cmd, f.push);
}
struct ScatterEvalFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementScatterPush push{};
};
void RecordScatterEval(smvk::CommandBuffer& cmd,
                       const smvk::FrameContext& fc,
                       const smvk::PassData& pd) {
    const ScatterEvalFrame& f = fc.rg->FrameData().Get<ScatterEvalFrame>(pd.frameSlot);
    ::tour::PlacementScatterPrograms::PushAndDispatchScatter(cmd, *f.program, f.push);
}
struct ConstraintFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementConPush push{};
    uint32_t width = 0;
};
void RecordConstraint(smvk::CommandBuffer& cmd,
                      const smvk::FrameContext& fc,
                      const smvk::PassData& pd) {
    const ConstraintFrame& f = fc.rg->FrameData().Get<ConstraintFrame>(pd.frameSlot);
    ::tour::PlacementConstraint::PushAndDispatchCon(cmd, *f.program, f.push, f.width);
}
struct CullFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementCullPush push{};
    uint32_t groups = 0;
};
void RecordCull(smvk::CommandBuffer& cmd, const smvk::FrameContext& fc, const smvk::PassData& pd) {
    const CullFrame& f = fc.rg->FrameData().Get<CullFrame>(pd.frameSlot);
    ::tour::PlacementCullPrograms::PushAndDispatchCull(cmd, *f.program, f.push, f.groups);
}
struct PrefixFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementCullPush push{};
};
void RecordPrefix(smvk::CommandBuffer& cmd,
                  const smvk::FrameContext& fc,
                  const smvk::PassData& pd) {
    const PrefixFrame& f = fc.rg->FrameData().Get<PrefixFrame>(pd.frameSlot);
    ::tour::PlacementCullPrograms::PushAndDispatchPrefix(cmd, *f.program, f.push);
}
struct ScatterVisFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementScatterVisPush push{};
    uint32_t groups = 0;
};
void RecordScatterVis(smvk::CommandBuffer& cmd,
                      const smvk::FrameContext& fc,
                      const smvk::PassData& pd) {
    const ScatterVisFrame& f = fc.rg->FrameData().Get<ScatterVisFrame>(pd.frameSlot);
    ::tour::PlacementCullPrograms::PushAndDispatchScatterVis(cmd, *f.program, f.push, f.groups);
}
struct DrawBuildFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementDrawBuildPush push{};
};
void RecordDrawBuild(smvk::CommandBuffer& cmd,
                     const smvk::FrameContext& fc,
                     const smvk::PassData& pd) {
    const DrawBuildFrame& f = fc.rg->FrameData().Get<DrawBuildFrame>(pd.frameSlot);
    ::tour::PlacementCullPrograms::PushAndDispatchDrawBuild(cmd, *f.program, f.push);
}
struct MeshEmitFrame {
    smvk::MeshParticles* mp = nullptr;
    smvk::MeshParticlesEmitPush push{};
};
void RecordMeshEmit(smvk::CommandBuffer& cmd,
                    const smvk::FrameContext& fc,
                    const smvk::PassData& pd) {
    const MeshEmitFrame& f = fc.rg->FrameData().Get<MeshEmitFrame>(pd.frameSlot);
    f.mp->PushAndDispatchEmit(cmd, f.mp->emitProgram, f.push);
}
struct MeshSimFrame {
    smvk::MeshParticles* mp = nullptr;
    smvk::MeshParticlesSimPush push{};
};
void RecordMeshSim(smvk::CommandBuffer& cmd,
                   const smvk::FrameContext& fc,
                   const smvk::PassData& pd) {
    const MeshSimFrame& f = fc.rg->FrameData().Get<MeshSimFrame>(pd.frameSlot);
    f.mp->PushAndDispatchSim(
        cmd, f.mp->simProgram, f.push, f.mp->SimGroupsFor(f.push.maxParticles));
}
struct MeshCullFrame {
    smvk::MeshParticles* mp = nullptr;
    smvk::MeshParticlesCullPush push{};
};
void RecordMeshCull(smvk::CommandBuffer& cmd,
                    const smvk::FrameContext& fc,
                    const smvk::PassData& pd) {
    const MeshCullFrame& f = fc.rg->FrameData().Get<MeshCullFrame>(pd.frameSlot);
    f.mp->PushAndDispatchCull(cmd, f.mp->cullProgram, f.push);
}
struct MeshPrefixFrame {
    smvk::MeshParticles* mp = nullptr;
    smvk::MeshParticlesPrefixPush push{};
};
void RecordMeshPrefix(smvk::CommandBuffer& cmd,
                      const smvk::FrameContext& fc,
                      const smvk::PassData& pd) {
    const MeshPrefixFrame& f = fc.rg->FrameData().Get<MeshPrefixFrame>(pd.frameSlot);
    f.mp->PushAndDispatchPrefix(cmd, f.mp->prefixProgram, f.push);
}
struct MeshScatterFrame {
    smvk::MeshParticles* mp = nullptr;
    smvk::MeshParticlesScatterPush push{};
};
void RecordMeshScatter(smvk::CommandBuffer& cmd,
                       const smvk::FrameContext& fc,
                       const smvk::PassData& pd) {
    const MeshScatterFrame& f = fc.rg->FrameData().Get<MeshScatterFrame>(pd.frameSlot);
    f.mp->PushAndDispatchScatter(cmd, f.mp->scatterProgram, f.push);
}
struct MeshDrawBuildFrame {
    smvk::MeshParticles* mp = nullptr;
    ::tour::PlacementDrawBuildPush push{};
};
void RecordMeshDrawBuild(smvk::CommandBuffer& cmd,
                         const smvk::FrameContext& fc,
                         const smvk::PassData& pd) {
    const MeshDrawBuildFrame& f = fc.rg->FrameData().Get<MeshDrawBuildFrame>(pd.frameSlot);
    f.mp->PushAndDispatchDrawBuild(cmd, f.mp->buildProgram, f.push);
}
struct DrawFrame {
    smvk::ShaderProgram* program = nullptr;
    ::tour::PlacementVsPush tail{};
    smvk::BufferHandle indirectBuf{};
};
void RecordDraw(smvk::CommandBuffer& cmd, const smvk::FrameContext& fc, const smvk::PassData& pd) {
    const DrawFrame& f = fc.rg->FrameData().Get<DrawFrame>(pd.frameSlot);
    cmd.BindStaticVertexFmt();
    cmd.BindRenderPipeline(*f.program,
                           ::tour::Static,
                           tour::PlacementDrawPrograms::OpaqueDepth(),
                           smvk::StencilSettings{},
                           smvk::BlendSettings{},
                           smvk::MSAASettings{},
                           smvk::RasterSettings{.cullMode = smvk::CullMode::None});
    cmd.PushConstants(
        ::tour::kPlacementVsPushOffset, sizeof(f.tail), &f.tail, smvk::ShaderStage::All);
    for (int p = 0; p < 3; ++p)
        cmd.DrawIndexedIndirect(f.indirectBuf,
                                uint64_t(p) * ::tour::kPlacementIndirectStride,
                                1,
                                ::tour::kPlacementIndirectStride);
}

// ---------------------------------------------------------------------------
// Frame host: one hidden window + RM + swapchain + rendergraph. Each
// RunFrame records passes onto a fresh graph, executes one swapchain
// frame and returns (the uploads recorded before it — ClearTile /
// params / domain data — flush inside EndAndPresentFramebuffer ahead of
// the submit, semaphore-ordered).
// ---------------------------------------------------------------------------
struct GpuHost {
    SDL_Window* window = nullptr;
    smvk::ResourceManager* rm = nullptr;
    smvk::Swapchain* swap = nullptr;
    smvk::RenderGraph* rg = nullptr;

    void RunFrame(const std::function<void(smvk::RenderGraph&)>& record) {
        rg->NewFrame();
        record(*rg);
        smvk::Framebuffer fb = swap->AcquireFramebuffer();
        rm->UpdateDescriptors(fb.frameIndex);
        smvk::FrameContext fc{};
        fc.rg = rg;
        rg->Execute(fb, &fc);
        swap->EndAndPresentFramebuffer(fb);
    }
};

// ---------------------------------------------------------------------------
// Parity comparison: the GPU append order is arbitrary (atomics), so
// both sides are sorted by the per-instance UNIQUE key (stableLow,
// customB) and compared field-by-field.
//
// The parity CONTRACT (placement_eval.h — the CPU is the oracle):
// accept/reject + prototype decisions must be EXACT (integer fields:
// stableLow, customB, prototypeId — quantize-before-threshold makes the
// accept deterministic), while transforms (position/yaw/scale) may
// differ in the last ULP (different fma/rounding on GPU). So the
// integer identity fields compare bitwise and the float3 transform
// fields compare with a 1e-5 tolerance.
// ---------------------------------------------------------------------------
bool NearlyEqualF(float a, float b) {
    return std::fabs(a - b) <= 1e-5f * std::max(1.0f, std::fabs(a) + std::fabs(b));
}

bool SortedEqual(std::vector<::tour::RenderInstance> a, std::vector<::tour::RenderInstance> b) {
    if (a.size() != b.size())
        return false;
    auto key = [](const ::tour::RenderInstance& r) {
        return std::pair<uint32_t, uint32_t>(r.stableLow, r.customB);
    };
    std::sort(
        a.begin(), a.end(), [&](const ::tour::RenderInstance& l, const ::tour::RenderInstance& r) {
            return key(l) < key(r);
        });
    std::sort(
        b.begin(), b.end(), [&](const ::tour::RenderInstance& l, const ::tour::RenderInstance& r) {
            return key(l) < key(r);
        });
    for (size_t i = 0; i < a.size(); ++i) {
        const ::tour::RenderInstance& x = a[i];
        const ::tour::RenderInstance& y = b[i];
        const bool identity =
            x.stableLow == y.stableLow && x.customB == y.customB && x.prototypeId == y.prototypeId;
        const bool transform =
            NearlyEqualF(x.position.x, y.position.x) && NearlyEqualF(x.position.y, y.position.y) &&
            NearlyEqualF(x.position.z, y.position.z) && NearlyEqualF(x.rotation.x, y.rotation.x) &&
            NearlyEqualF(x.rotation.y, y.rotation.y) && NearlyEqualF(x.rotation.z, y.rotation.z) &&
            NearlyEqualF(x.rotation.w, y.rotation.w) && NearlyEqualF(x.scale.x, y.scale.x) &&
            NearlyEqualF(x.scale.y, y.scale.y) && NearlyEqualF(x.scale.z, y.scale.z);
        if (!identity || !transform) {
            std::fprintf(
                stderr,
                "[place-gpu] first diff at %zu/%zu: "
                "gpu(pos %.6f %.6f %.6f rot %.3f %.3f %.3f %.3f scale %.3f proto %u low %08x cb %u)"
                " cpu(pos %.6f %.6f %.6f rot %.3f %.3f %.3f %.3f scale %.3f proto %u low %08x cb "
                "%u)"
                " identity=%d transform=%d\n",
                i,
                a.size(),
                x.position.x,
                x.position.y,
                x.position.z,
                x.rotation.x,
                x.rotation.y,
                x.rotation.z,
                x.rotation.w,
                x.scale.x,
                x.prototypeId,
                x.stableLow,
                x.customB,
                y.position.x,
                y.position.y,
                y.position.z,
                y.rotation.x,
                y.rotation.y,
                y.rotation.z,
                y.rotation.w,
                y.scale.x,
                y.prototypeId,
                y.stableLow,
                y.customB,
                int(identity),
                int(transform));
            return false;
        }
    }
    return true;
}

// Is `needle` a subset of `hay` (same multiset keying)? The guard's
// survivors are an arbitrary capacity-sized subset of the oracle's
// accepted set.
bool SortedSubset(const std::vector<::tour::RenderInstance>& needle,
                  const std::vector<::tour::RenderInstance>& hay) {
    if (needle.size() > hay.size())
        return false;
    auto key = [](const ::tour::RenderInstance& r) {
        return std::pair<uint32_t, uint32_t>(r.stableLow, r.customB);
    };
    std::vector<std::pair<uint32_t, uint32_t>> nk, hk;
    nk.reserve(needle.size());
    hk.reserve(hay.size());
    for (const ::tour::RenderInstance& r : needle)
        nk.push_back(key(r));
    for (const ::tour::RenderInstance& r : hay)
        hk.push_back(key(r));
    std::sort(nk.begin(), nk.end());
    std::sort(hk.begin(), hk.end());
    return std::includes(hk.begin(), hk.end(), nk.begin(), nk.end());
}

// Build + upload a proto table (bounds + distance from the layer, index
// range from the seeds) for the BDA-carried pushes. The cull reads
// bounds/distance; the draw-build reads the index range.
struct ProtoTableUpload {
    smvk::Holder<smvk::BufferHandle> buffer;
    smvk::LogicalBufferHandle logical{};
    uint32_t count = 0;
    [[nodiscard]] uint64_t BDA(smvk::ResourceManager& rm) const {
        return rm.GetBufferDeviceAddress(buffer);
    }
};
ProtoTableUpload MakeProtoTable(smvk::ResourceManager& rm,
                                smvk::RenderGraph& rg,
                                const ::tour::PlacementSystem::LayerBinding& layer,
                                const ::tour::PlacementIndirectCmd* seeds,
                                uint32_t count) {
    ProtoTableUpload t;
    t.count = count;
    std::vector<::tour::PlacementProtoRow> rows(count);
    for (uint32_t i = 0; i < count; ++i) {
        const ::tour::Prototype& p = layer.prototypes.at(i);
        const glm::vec3 c = (p.boundsMin + p.boundsMax) * 0.5f;
        const glm::vec3 h = (p.boundsMax - p.boundsMin) * 0.5f;
        rows[i].bounds = glm::vec4(c, glm::length(h));
        rows[i].drawDistance = p.maxDrawDistance;
        rows[i].indexCount = seeds[i].indexCount;
        rows[i].firstIndex = seeds[i].firstIndex;
        rows[i].vertexOffset = seeds[i].vertexOffset;
    }
    t.buffer = rm.CreateBuffer(
        count * sizeof(::tour::PlacementProtoRow), smvk::BufferType_Storage, "test proto table");
    rm.UploadDataToBuffer(t.buffer,
                          rows.data(),
                          count * sizeof(::tour::PlacementProtoRow),
                          smvk::PipelineStageBit_Compute,
                          smvk::AccessFlags::ShaderRead,
                          0,
                          0);
    t.logical = rg.AddExternalBuffer(t.buffer, "test proto table");
    return t;
}

::tour::GridDomain MakeGrid(glm::vec3 origin, uint32_t cells) {
    ::tour::GridDomain g;
    g.origin = origin;
    g.extent = glm::vec2(64.0f, 64.0f);
    g.cellsX = cells;
    g.cellsZ = cells;
    return g;
}

::tour::PlacementSystem::LayerBinding MakeLayer(uint64_t id, float density, uint32_t candidates) {
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = id;
    lb.program.graphSeed = 0x123456789ABCull;
    lb.program.nodeId = 3;
    lb.program.instrs = {::tour::OpConst(density)};
    lb.program.acceptIndex = 0;
    lb.config.candidatesPerTile = candidates;
    lb.config.minScale = 0.7f;
    lb.config.maxScale = 1.3f;
    return lb;
}

// ---------------------------------------------------------------------------
// Compound-program builders (PR02 parity: the kernels run the ACTUAL
// graph SSA — noise, slope, altitude, remap/power chains — not the old
// density+noise shortcut).
// ---------------------------------------------------------------------------
void BuildGridCompoundProgram(::tour::PlacementProgram& prog) {
    prog.instrs = {
        ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.05f, 0.0f, 0.0f, 0.0f}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.13f, 7.5f, -3.0f, 0.0f}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Power, .a = 1, .params = {2.0f, 0, 0, 0}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 2},
        ::tour::FieldInstr{
            .op = ::tour::FieldOp::Remap, .a = 3, .params = {0.1f, 0.9f, 0.15f, 1.0f}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Smoothstep, .a = 4, .params = {0.2f, 0.8f}},
    };
    prog.acceptIndex = 5;
}

void BuildMeshCompoundProgram(::tour::PlacementProgram& prog) {
    // Slope-gated noise: the folded mesh's normals drive the mask.
    prog.instrs = {
        ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {12.0f, 45.0f, 0, 0}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.09f, 0, 0, 0}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Clamp01, .a = 2},
    };
    prog.acceptIndex = 3;
}

void BuildHfCompoundProgram(::tour::PlacementProgram& prog) {
    // The meadow stack: altitude band * slope * noise, remapped up.
    prog.instrs = {
        ::tour::FieldInstr{.op = ::tour::FieldOp::AltitudeMask, .params = {0.5f, 2.0f, 6.0f, 9.0f}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {8.0f, 35.0f, 0, 0}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.07f, 0, 0, 0}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 3, .b = 2},
        ::tour::FieldInstr{
            .op = ::tour::FieldOp::Remap, .a = 4, .params = {0.0f, 0.8f, 0.1f, 0.95f}},
    };
    prog.acceptIndex = 5;
}

struct TestGround {
    uint64_t patches;
    uint32_t width = 1, atlas = 0;
    glm::vec2 origin{};
    float blockSize = 64, invSize = 1.f / 64, base = 0, range = 1;
    uint32_t crownSlot = UINT32_MAX;
    float crownRange = 0;
    uint32_t root = 0x80000001u;
    uint32_t cells[64]{};
    uint32_t pad = 0;
    glm::vec4 region{0, 0, 64, 0};
    uint64_t samples;
    uint32_t first = 0, grid = 17 | (1 << 8) | (1 << 16);
    glm::vec4 sphere{};
    glm::vec2 data[17 * 17]{};
    // Keep the mock track window off this patch. A zero snow line
    // disables texture sampling while exercising the contact grid.
    int32_t trackOrigin[2]{100, 100};
    float bumps = 0.f, snowLine = 0.f;
};
static_assert(offsetof(TestGround, root) == 48 && offsetof(TestGround, region) == 312 &&
              offsetof(TestGround, data) == 360);

struct SpriteEmitFrame {
    smvk::ShaderProgram* program = nullptr;
    smvk::ParticlesEmitPush push{};
};

void RecordSpriteEmit(smvk::CommandBuffer& cmd,
                      const smvk::FrameContext& fc,
                      const smvk::PassData& pd) {
    const auto& f = fc.rg->FrameData().Get<SpriteEmitFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*f.program);
    cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::All);
    cmd.Dispatch(f.push.emitterCount + 1, 1, 1); // one point contact on row zero
}

void TestSpriteEmission(GpuHost& host) {
    auto& rm = *host.rm;
    auto& rg = *host.rg;
    smvk::Particles pool;
    smvk::ParticlesDesc desc;
    desc.maxParticles = 4096;
    constexpr auto last = tour::limits::MaxParticleEmitters - 1;
    auto tooMany = desc;
    tooMany.maxEmitters++;
    Check(!pool.Ensure(rm, rg, 2, tooMany), "gpu.spray-invalid-emitter-count");
    if (!pool.Ensure(rm, rg, 2, desc)) {
        Check(false, "gpu.spray-create");
        return;
    }

    // One 64 m ground block. The steep ribbon is much wider than the
    // observer's disc. A bank above the water hides all points at x <= 28.
    struct Reach {
        TestGround ground;
        tour::RiverSegment ribbon{{32, 17, 12, 0, -160, 0, .3f},
                                  4,
                                  {32, 5, 52, 40, -160, 0, .3f},
                                  1};
        uint32_t segment = 0;
    } reach{};
    auto buffer = rm.CreateBuffer(sizeof(reach), smvk::BufferType_Storage, "spray test reach");
    auto logical = rg.AddExternalBuffer(buffer, "spray test reach");
    const auto base = rm.GetBufferDeviceAddress(buffer);
    reach.ground.patches = base + offsetof(TestGround, region);
    reach.ground.samples = base + offsetof(TestGround, data);
    reach.ground.grid = 17 | (1 << 8);
    for (int i = 0; i < 17 * 17; ++i)
        reach.ground.data[i].x = i % 17 <= 7 ? 40.f : 0.f;

    smvk::ParticleEmitterGpu rows[last + 1];
    // An inactive gap separates the first and last rows in both flights.
    for (auto& row : rows)
        row.life.z = 0.f;
    rows[0].position.x = -20.f;
    rows[0].life = {2, 2, 258, float(smvk::kParticleShape_Point)};
    // Dry, flat bank, no river atlas. The middle row must still sample
    // terrain independently of the final emitter's rapid segments.
    auto& drift = rows[1];
    drift.position = {14, .2f, 32, 3};
    drift.direction = {1, .2f, 0, 0};
    drift.velocity = {1, 1, 0, 0};
    drift.life = {1, 1, 128, float(smvk::kParticleShape_TerrainDrift)};
    drift.size.w = 1.f; // heath
    for (auto& sample : reach.ground.data)
        sample.y = glm::uintBitsToFloat(0xff0000ffu);
    rows[last].position = {32, 11, 32, 12};
    rows[last].life = {2, 2, 4096, float(smvk::kParticleShape_Rapid)};
    const smvk::ParticleContactGpu hit{{-10, 0, 0}, 0, {0, 0, 0}, 33.f};
    std::vector<smvk::ParticleGpu> data(desc.maxParticles);
    uint32_t lastWet = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        if (i == 2) {
            for (auto& sample : reach.ground.data)
                sample.x = 40.f;
        }
        rm.UploadDataToBuffer(buffer,
                              &reach,
                              sizeof(reach),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead);
        smvk::ParticlesEmitPush push;
        push.emitterCount = pool.UpdateEmitters(rm, i % 2, rows, last + 1, {&hit, 1});
        push.emitters = pool.EmittersAddress(rm, i % 2);
        push.contacts = push.emitters + sizeof(rows);
        push.emitterState = pool.EmitterStateAddress(rm);
        push.particles = pool.ParticlesAddress(rm);
        push.freeList = pool.FreeListAddress(rm);
        push.maxParticles = desc.maxParticles;
        push.dt = .25f; // 64.5 point births per frame plus a separate 33-hit burst
        push.frameSeed = 17 + i;
        push.time = i * push.dt;
        push.ground = base;
        push.rivers = base + offsetof(Reach, ribbon);
        push.rapids = base + offsetof(Reach, segment);
        push.rapidCount = 1;
        push.waterLevel = i == 1 ? 36.f : 0.f; // reject wet bank on second frame
        push.snowLine = i == 2 ? 10.f : 0.f;   // reject alpine bank on third frame
        host.RunFrame([&](smvk::RenderGraph& g) {
            auto& pass = pool.AddEmitPass(g);
            smvk::BufferSyncRequest read{};
            read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
            pass.AddBufferHint(logical, read);
            auto& frame = g.PassFrameData<SpriteEmitFrame>(pass);
            frame.program = &pool.emitProgram;
            frame.push = push;
            pass.SetRecordFn(&RecordSpriteEmit);
        });
        rm.FlushUploads();
        rm.WaitForUploads();
        Check(rm.DownloadDataFromBuffer(
                  pool.particlesBuffer, data.data(), data.size() * sizeof(smvk::ParticleGpu)),
              "gpu.spray-readback");
        uint32_t count = 0, contacts = 0, wet[2]{}, driftCount = 0, invalidDrift = 0, invalid = 0;
        for (const auto& p : data) {
            if (p.posLife.w <= 0.f)
                continue;
            const auto v = glm::vec3(p.posLife);
            if (p.params.y == 0.f) {
                count += v.x == -20.f;
                contacts += v.x == -10.f;
            } else if (p.params.y == 1.f) {
                ++driftCount;
                if (std::abs(v.y - 40.2f) > .001f || p.velSize.x <= 0 || p.velSize.y <= 0 ||
                    glm::length(glm::vec2(v.x - 14.f, v.z - 32.f)) > 3.001f)
                    ++invalidDrift;
            } else {
                const auto offset = glm::vec2(v.x, v.z) - glm::vec2(32.f);
                if (p.params.y != last ||
                    !(v.x > 28.f && v.y > 0.f && v.y < 24.f && glm::length(offset) <= 12.01f))
                    ++invalid;
                ++wet[offset.x < 8 * offset.y];
            }
        }
        // No sim pass here. Only the first frame accepted dry drift candidates.
        Check(driftCount == 32, "gpu.drift-dry-only");
        Check(!invalidDrift, "gpu.drift-height-footprint-and-launch");
        Check(count == (i + 1) * 129 / 2, "gpu.spray-carry-once");
        Check(contacts == (i + 1) * 33, "gpu.spray-contact-independent");
        Check(!invalid && wet[0] > 4 && wet[1] > 4, "gpu.spray-both-faces-above-ground");
        const auto total = wet[0] + wet[1];
        Check(i == 2 ? total == lastWet : total > lastWet + 48, "gpu.spray-dry-rejection");
        lastWet = total;
    }
    pool.Destroy(rg);
    rg.FreeBuffer(logical);
}

// Harvest actual island field inputs at the launch camera. Exercise the
// ordinary single-prototype rule on this window. Forest species, jitter,
// crowns and root grading remain exclusive to the canopy renderer.
bool IslandFields(const char* path, TileID& tile, WorldTileData& data) {
    std::string err;
    auto image = PakImage::MapFile(path, err);
    if (!image) {
        std::fprintf(stderr, "island map: %s\n", err.c_str());
        return false;
    }
    auto reader = PakReader::Open({image->data(), image->size()}, err);
    auto world = std::make_unique<World>();
    const auto& src = world->terrainSource;
    if (!reader || !world->LoadTerrainFromPak(*reader, err, image) || !src.hasTerrain) {
        std::fprintf(stderr, "missing or invalid island terrain: %s\n", err.c_str());
        return false;
    }
    const auto& meta = src.hfield.meta;
    WorldMaskGrid masks{&src.masks,
                        smvk::terrain::BlocksPerAxis(meta),
                        smvk::terrain::kMaskTileRes,
                        src.maskPages,
                        meta.resolution};
    const auto width = CanopyConfig::TileSize(meta);
    tile = {int32_t(9523.47f / width), 0, int32_t(6694.55f / width)};
    std::fprintf(
        stderr, "island tile=(%d,0,%d) width=%g density channel=1\n", tile.x, tile.z, width);
    return BuildWorldTileDomain(src.hfield,
                                masks,
                                width,
                                tile.x,
                                tile.z,
                                WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes)),
                                data,
                                CanopyConfig::Stride(meta),
                                1);
}

// A pass times a batch of independent scatters with distinct writable slots.
// One dispatch can otherwise be shorter than the surrounding timestamp
// pipeline. Normalize the batch duration and read back every output.
constexpr uint32_t fieldBatch = 8;
struct FieldBatchFrame {
    smvk::ShaderProgram* program;
    const PlacementScatterPush* pushes;
};

void RecordFieldBatch(smvk::CommandBuffer& cmd,
                      const smvk::FrameContext& fc,
                      const smvk::PassData& pd) {
    const auto& f = fc.rg->FrameData().Get<FieldBatchFrame>(pd.frameSlot);
    for (unsigned i = 0; i < fieldBatch; ++i)
        PlacementScatterPrograms::PushAndDispatchScatter(cmd, *f.program, f.pushes[i]);
}

// Pair two cooks of the same terrain to isolate changes to the stand mix.
// This is outside the GPU timing loop. Only the collision prototype may change.
static std::unique_ptr<World> LoadCanopyWorld(const char* path) {
    std::string err;
    auto image = PakImage::MapFile(path, err);
    if (!image) {
        std::fprintf(stderr, "%s: %s\n", path, err.c_str());
        return {};
    }
    auto reader = PakReader::Open({image->data(), image->size()}, err);
    auto world = std::make_unique<World>();
    const auto& src = world->terrainSource;
    if (!reader || !world->LoadTerrainFromPak(*reader, err, image) || !src.hasTerrain ||
        !src.ecotopeCollections || src.ecotopeCollections->canopy.size() != 8) {
        std::fprintf(
            stderr, "%s: expected the eight-species island canopy: %s\n", path, err.c_str());
        return {};
    }
    return world;
}

static WorldMaskGrid CanopyMasks(const TerrainSource& src) {
    const auto& meta = src.hfield.meta;
    return {&src.masks,
            smvk::terrain::BlocksPerAxis(meta),
            smvk::terrain::kMaskTileRes,
            src.maskPages,
            meta.resolution,
            src.ecotopeCollections};
}

struct CanopyComparison {
    unsigned changedStands{}, changedTrunks{};

    bool Compare(const TerrainSource& before,
                 TileID tile,
                 const WorldTileData& current,
                 std::span<const TrunkShape> shapes,
                 const std::vector<TreeCylinder>& trees) {
        const auto& meta = before.hfield.meta;
        WorldTileData control;
        if (!BuildWorldTileDomain(before.hfield,
                                  CanopyMasks(before),
                                  CanopyConfig::TileSize(meta),
                                  tile.x,
                                  tile.z,
                                  WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes)),
                                  control,
                                  CanopyConfig::Stride(meta)) ||
            current.domain.extentMin != control.domain.extentMin ||
            current.domain.extentMax != control.domain.extentMax ||
            current.stands.size() != control.stands.size())
            return false;
        for (size_t i = 0; i < control.stands.size(); ++i) {
            const auto delta = current.stands[i] ^ control.stands[i];
            if (delta >> 24)
                return false;
            changedStands += delta != 0;
        }
        std::vector<TreeCylinder> old;
        QueryCanopy(control,
                    tile,
                    shapes,
                    control.domain.extentMin,
                    control.domain.extentMax + glm::vec2(1.f),
                    old);
        if (old.size() != trees.size())
            return false;
        // QueryCanopy visits cells in lattice order, before the GPU join sorts by ID.
        for (size_t i = 0; i < trees.size(); ++i) {
            const auto& a = old[i];
            const auto& b = trees[i];
            if (a.id != b.id || a.root != b.root || a.scale != b.scale)
                return false;
            for (const auto* t : {&a, &b})
                if (t->species >= shapes.size() ||
                    t->radius != shapes[t->species].radius * t->scale ||
                    t->height != shapes[t->species].height * t->scale)
                    return false;
            changedTrunks += a.species != b.species;
        }
        return true;
    }
};

// Reuse the production terrain pager, stand resolver, tile activation and
// scatter pass. The 8x8 window matches the island flight after its first
// column streams in. HEAD and the field module consume the very same BDAs.
bool BenchmarkCanopy(GpuHost& host,
                     const char* headPath,
                     const char* pakPath,
                     const char* controlPath) {
    constexpr unsigned tiles = 64, batches = tiles / fieldBatch;
    constexpr unsigned cells = CanopyConfig::Side * CanopyConfig::Side;
    constexpr unsigned samples = 200;
    static_assert(tiles % fieldBatch == 0 && samples % batches == 0);
    static_assert((batches - 1) * 2 >= smvk::limits::MaxFramesInFlight);
    auto& rm = *host.rm;
    auto& rg = *host.rg;
    auto world = LoadCanopyWorld(pakPath);
    auto control = controlPath ? LoadCanopyWorld(controlPath) : nullptr;
    if (!world || (controlPath && !control))
        return false;
    CanopyComparison comparison;
    const auto& src = world->terrainSource;
    const auto& meta = src.hfield.meta;
    auto masks = CanopyMasks(src);
    PlacementSystem::LayerBinding layer;
    layer.domainKind = DomainKind::Heightfield;
    layer.programId = layer.program.graphSeed = CanopyConfig::Seed;
    layer.program.nodeId = CanopyConfig::Node;
    layer.program.instrs = {{FieldOp::EcotopeMask}};
    layer.config.candidatesPerTile = cells;
    layer.config.minScale = CanopyConfig::MinScale;
    layer.config.maxScale = CanopyConfig::MaxScale;
    for (size_t i = 0; i < src.ecotopeCollections->canopy.size(); ++i)
        layer.prototypes.add(Prototype{});
    auto rt = std::make_unique<PlacementWorldRuntime>();
    rt->layer = &layer;
    rt->hfield = &src.hfield;
    rt->masks = &masks;
    rt->canopy = true;
    rt->fieldMode = PlacementFieldMode::Combined;
    rt->tileSize = CanopyConfig::TileSize(meta);
    rt->harvestStride = CanopyConfig::Stride(meta);
    rt->haloMeters = WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes));
    rt->maskChannel = 1;
    rt->maxInstancesPerTile = cells;
    rt->slotBudget = tiles;
    rt->viewBudget = 1;
    PlacementScatterPrograms head;
    PlacementPass out;
    PlacementPassDesc desc{};
    desc.maxTiles = 2 * tiles;
    desc.maxInstancesPerTile = cells;
    if (rt->tileSize != 1000.f || readFile(headPath) != readFile(kPlacementHfTileCsPath) ||
        readFile(headPath) == readFile(kPlacementCanopyCsPath) ||
        !head.Ensure(rm, nullptr, headPath) || !rt->Create(rm, rg) || !rt->scatter.fieldsCanopy ||
        !out.Ensure(rm, rg, desc))
        return false;
    const glm::vec4 interest{5000.f, 3000.f, 13000.f, 11000.f};
    host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, &interest, 1, {}); });
    if (rt->fieldDispatches != tiles || rt->fieldFallbacks || rt->fieldFlagsSeen != 224u) {
        std::fprintf(stderr,
                     "canopy coverage %llu/%u, fallback %llu\n",
                     (unsigned long long)rt->fieldDispatches,
                     tiles,
                     (unsigned long long)rt->fieldFallbacks);
        return false;
    }
    // Private outputs for each arm and tile. A slot is next written at
    // least fourteen frames later, well beyond its in-flight lifetime.
    std::vector<PlacementScatterPush> pushes(2 * tiles);
    unsigned standTiles = 0;
    for (unsigned i = 0; i < tiles; ++i) {
        const auto& at = rt->active[i];
        if (!at.published || at.slot != int32_t(i) || at.data.eco.channels != 1)
            return false;
        const bool stands = !at.data.stands.empty();
        standTiles += stands;
        for (unsigned arm = 0; arm < 2; ++arm) {
            unsigned slot = arm * tiles + i;
            auto& push = pushes[slot];
            BuildScatterPush(layer,
                             at.key.tile,
                             out.TileInstancesAddress(rm, slot),
                             out.TileCountAddress(rm, slot),
                             at.params.Address(rm),
                             push);
            push.flags = 4u | (stands ? 16u : 0u) | (arm ? rt->fieldFlagsSeen : 0u);
        }
    }

    // One arm per frame, alternating order across pairs. Time the entire
    // eight-tile batch to include parallelism without summing pass timers.
    const char* names[] = {"IslandHead", "IslandCanopy"};
    auto armAt = [](unsigned f) { return (f ^ (f / 2)) & 1u; };
    double times[samples + 1][2]{};
    unsigned retired = 0;
    bool sawActivation = false;
    constexpr unsigned total = 2 * (samples + 1);
    for (unsigned f = 0; f < total + smvk::limits::MaxFramesInFlight && retired < total; ++f) {
        const auto arm = armAt(f);
        const auto first = (f / 2 % batches) * fieldBatch;
        const auto slot = arm * tiles + first;
        for (unsigned j = 0; j < fieldBatch; ++j)
            out.ClearTile(rm, slot + j);
        host.RunFrame([&](smvk::RenderGraph& g) {
            std::vector<smvk::LogicalBufferHandle> reads{rt->program.instrsL};
            for (unsigned j = 0; j < fieldBatch; ++j) {
                const auto& at = rt->active[first + j];
                reads.push_back(at.hf.heightsL);
                reads.push_back(at.eco.weightsL);
                if (j)
                    reads.push_back(at.params.logical);
            }
            auto& pass = PlacementScatterPrograms::AddScatterPass(
                g, out, slot, reads, rt->active[first].params.logical, names[arm]);
            smvk::BufferSyncRequest rw{};
            rw.barrierMasks.accessMask =
                smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
            rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            for (unsigned j = 1; j < fieldBatch; ++j) {
                pass.AddBufferHint(out.instanceLogicals[slot + j], rw);
                pass.AddBufferHint(out.countLogicals[slot + j], rw);
            }
            auto& data = g.PassFrameData<FieldBatchFrame>(pass);
            data.program = arm ? &rt->scatter.fieldsProgram : &head.hfProgram;
            data.pushes = &pushes[slot];
            pass.SetRecordFn(&RecordFieldBatch);
        });
        auto timers = host.swap->GetRetiredGpuTimings().passes;
        if (timers.empty())
            continue;
        if (!sawActivation && timers.size() == tiles && !retired) {
            sawActivation = std::all_of(timers.begin(), timers.end(), [](const auto& timer) {
                return timer.name == "PlacementCanopyMask" && timer.valid && timer.milliseconds > 0;
            });
            if (!sawActivation)
                return false;
            continue;
        }
        const unsigned expected = armAt(retired);
        if (!sawActivation || timers.size() != 1 || timers[0].name != names[expected] ||
            !timers[0].valid || !(timers[0].milliseconds > 0)) {
            std::fprintf(stderr,
                         "canopy timing mismatch %u got %s (%zu)\n",
                         retired,
                         timers[0].name.c_str(),
                         timers.size());
            return false;
        }
        times[retired / 2][expected] = timers[0].milliseconds / fieldBatch;
        ++retired;
    }
    if (retired != total)
        return false;

    // customB holds tint here, not the candidate index. Compare the entire
    // multiset of 56-byte records, so even low-ID collisions are unambiguous.
    uint32_t survivors = 0, painted = 0, speciesMask = 0, graded = 0;
    float maxRootError = 0;
    for (unsigned i = 0; i < tiles; ++i) {
        const auto& at = rt->active[i];
        std::vector<RenderInstance> ref, measured, live;
        auto download = [&](PlacementPass& pass, unsigned slot, auto& rows) {
            uint32_t overflow = 1;
            const auto count = pass.DownloadTile(rm, slot, rows, cells, &overflow);
            if (overflow || count > cells || count != rows.size())
                return false;
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
                return std::memcmp(&a, &b, sizeof(a)) < 0;
            });
            return true;
        };
        if (!download(out, i, ref) || !download(out, i + tiles, measured) ||
            !download(rt->pass, i, live))
            return false;
        for (const auto* rows : {&live, &measured}) {
            if (ref.size() != rows->size()) {
                std::fprintf(stderr,
                             "canopy (%d,%d) HEAD %zu candidate %zu\n",
                             at.key.tile.x,
                             at.key.tile.z,
                             ref.size(),
                             rows->size());
                return false;
            }
            for (size_t j = 0; j < ref.size(); ++j) {
                const auto* a = reinterpret_cast<const unsigned char*>(&ref[j]);
                const auto* b = reinterpret_cast<const unsigned char*>(&(*rows)[j]);
                const auto offset = std::mismatch(a, a + sizeof(RenderInstance), b).first - a;
                if (offset != sizeof(RenderInstance)) {
                    std::fprintf(stderr,
                                 "canopy (%d,%d) row %zu byte %zu ID %08x/%08x\n",
                                 at.key.tile.x,
                                 at.key.tile.z,
                                 j,
                                 size_t(offset),
                                 ref[j].stableLow,
                                 (*rows)[j].stableLow);
                    return false;
                }
            }
        }
        // Independently harvest all four source planes for the gameplay
        // query. Include candidates whose jitter rounds onto the upper edge.
        WorldTileData source;
        const auto tile = at.key.tile;
        if (!BuildWorldTileDomain(src.hfield,
                                  masks,
                                  rt->tileSize,
                                  tile.x,
                                  tile.z,
                                  rt->haloMeters,
                                  source,
                                  rt->harvestStride) ||
            source.eco.channels != 4)
            return false;
        TrunkShape shapes[8]{};
        for (unsigned j = 0; j < 8; ++j)
            shapes[j] = {.20f + .05f * j, 3.f + j};
        std::vector<TreeCylinder> trees;
        QueryCanopy(source,
                    tile,
                    shapes,
                    source.domain.extentMin,
                    source.domain.extentMax + glm::vec2(1.f),
                    trees);
        if (trees.size() != live.size()) {
            std::fprintf(stderr,
                         "canopy (%d,%d) CPU %zu GPU %zu\n",
                         tile.x,
                         tile.z,
                         trees.size(),
                         live.size());
            return false;
        }
        if (control && !comparison.Compare(control->terrainSource, tile, source, shapes, trees)) {
            std::fprintf(stderr,
                         "canopy (%d,%d) control changed site, scale, tint or collision\n",
                         tile.x,
                         tile.z);
            return false;
        }
        // Low ID alone can collide. XZ disambiguates the actual cells.
        std::sort(trees.begin(), trees.end(), [](const auto& a, const auto& b) {
            return std::tie(a.id.w[0], a.root.x, a.root.z) <
                   std::tie(b.id.w[0], b.root.x, b.root.z);
        });
        std::sort(live.begin(), live.end(), [](const auto& a, const auto& b) {
            return std::tie(a.stableLow, a.position.x, a.position.z) <
                   std::tie(b.stableLow, b.position.x, b.position.z);
        });
        for (size_t j = 0; j < live.size(); ++j) {
            const auto& tree = live[j];
            const auto& cpu = trees[j];
            // The native shader can contract the height interpolation.
            // Bound the gameplay contact to half a millimetre. GPU-to-GPU
            // comparison above is exact even for the height and root grade.
            const float dy = std::abs(cpu.root.y - (tree.position.y - .45f * tree.scale.x));
            maxRootError = std::max(maxRootError, dy);
            if (cpu.id.w[0] != tree.stableLow || cpu.species != tree.prototypeId ||
                tree.prototypeId >= 8 || cpu.root.x != tree.position.x ||
                cpu.root.z != tree.position.z || cpu.scale != tree.scale.x || !(dy < .0005f)) {
                std::fprintf(stderr,
                             "canopy (%d,%d) CPU/GPU %08x/%08x species %u/%u "
                             "delta X %.9g Y %.9g Z %.9g scale %.9g\n",
                             tile.x,
                             tile.z,
                             cpu.id.w[0],
                             tree.stableLow,
                             cpu.species,
                             tree.prototypeId,
                             cpu.root.x - tree.position.x,
                             dy,
                             cpu.root.z - tree.position.z,
                             cpu.scale - tree.scale.x);
                return false;
            }
            ++survivors;
            painted += bool(tree.customB & (1u << 16));
            graded += tree.rootGrade != 0;
            speciesMask |= 1u << tree.prototypeId;
        }
    }
    if (control)
        std::fprintf(stderr,
                     "canopy control changed stands=%u species/trunks=%u\n",
                     comparison.changedStands,
                     comparison.changedTrunks);
    std::fprintf(stderr, "canopy CPU trunks=%u max root error=%.9g m\n", survivors, maxRootError);
    std::printf("CANOPY_WORK %u %u %u %u %u %u %u %u\n",
                tiles,
                cells,
                survivors,
                standTiles,
                painted,
                graded,
                speciesMask,
                fieldBatch);
    for (unsigned i = 0; i <= samples; ++i)
        std::printf("CANOPY_GPU %u %.9f %.9f\n", i, times[i][0], times[i][1]);
    out.Destroy(rg);
    rt->Destroy(rg);
    return survivors && graded && speciesMask == 255u && (!standTiles || painted);
}

// Run the actual heightfield kernels in one device and command stream.
// The comparison module is the unmodified shader from a separate HEAD build.
// Each arm has private output per flight. Only one arm runs per frame.
// Retired GPU timestamps exclude counter uploads, CPU work and readbacks.
bool BenchmarkFields(GpuHost& host,
                     const char* headPath,
                     bool dense,
                     bool small,
                     const char* island) {
    using Mode = PlacementFieldMode;
    const uint32_t candidates = island  ? CanopyConfig::Side * CanopyConfig::Side
                                : small ? 320u
                                        : 65536u;
    constexpr uint32_t arms = 5;
    constexpr uint32_t flights = smvk::limits::MaxFramesInFlight;
    constexpr const char* names[arms] = {"Head", "Baseline", "Schedule", "Direct", "Combined"};
    constexpr Mode modes[arms] = {
        Mode::Baseline, Mode::Baseline, Mode::Schedule, Mode::DirectMask, Mode::Combined};
    constexpr uint32_t expected[arms] = {0, 0, 96, 128, 224};
    auto& rm = *host.rm;
    auto& rg = *host.rg;
    PlacementScatterPrograms head, current;
    if (readFile(headPath) == readFile(kPlacementHfFieldsCsPath) ||
        !head.Ensure(rm, nullptr, headPath) || !current.EnsureFields(rm))
        return false;
    PlacementPass pass;
    PlacementPassDesc desc;
    constexpr unsigned slots = arms * flights * fieldBatch;
    desc.maxTiles = slots;
    desc.maxInstancesPerTile = candidates;
    WorldTileData window;
    auto& hf = window.heights;
    auto& mask = window.eco;
    TileID tile{-9, 0, 43};
    auto layer = MakeLayer(41, 0.f, candidates);
    if (island) {
        if (!IslandFields(island, tile, window))
            return false;
        layer.program.graphSeed = CanopyConfig::Seed;
        layer.program.nodeId = CanopyConfig::Node;
        layer.config.minScale = CanopyConfig::MinScale;
        layer.config.maxScale = CanopyConfig::MaxScale;
    } else {
        hf.width = hf.height = 257;
        mask.width = mask.height = hf.width;
        mask.channels = 2;
        mask.weights.resize(2 * mask.width * mask.height);
        for (uint32_t i = 0; i < hf.width * hf.height; ++i) {
            hf.heights.push_back(float(SplitMix32(i) & 4095) / 256.f);
            // Channel 0 is zero. Reading the wrong channel cannot pass parity.
            const float w = float(SplitMix32(i + 743) & 255) / 1024.f;
            mask.weights[hf.width * hf.height + i] = dense ? 1.f - w : w;
        }
        window.domain = {&hf, {0, 0}, {256, 256}};
    }
    layer.domainKind = DomainKind::Heightfield;
    layer.heightfield = &window.domain;
    layer.ecotope = &mask;
    layer.program.instrs = {{FieldOp::EcotopeMask, 0, 0, {island ? 0.f : 1.f, 0, 0, 0}}};
    layer.prototypes.add(Prototype{});
    const auto replay =
        PlacementReplay::Capture(layer, tile, PlacementReplay::Rotation::FieldShader);
    PlacementProgramGpu program;
    PlacementHeightfieldGpu heights;
    PlacementEcoMaskGpu eco;
    PlacementParamsGpu params;
    if (!replay || !pass.Ensure(rm, rg, desc) || !program.Upload(rm, rg, layer, 1) ||
        !heights.Upload(rm, rg, hf) || !eco.Upload(rm, rg, mask))
        return false;
    ScatterBDAs bdas{};
    bdas.heights = heights.Address(rm);
    PlacementDomainParams data{};
    auto maskView = PlacementEcoMaskGpu::ViewOf(mask);
    maskView.bda = eco.View(rm).bda;
    if (!FillScatterParams(layer, program.View(rm), maskView, bdas, data) ||
        !params.Upload(rm, rg, data))
        return false;
    PlacementScatterPush pushes[slots]{};
    for (uint32_t slot = 0; slot < slots; ++slot) {
        auto& push = pushes[slot];
        BuildScatterPush(layer,
                         tile,
                         pass.TileInstancesAddress(rm, slot),
                         pass.TileCountAddress(rm, slot),
                         params.Address(rm),
                         push);
        push.flags =
            program.HeightfieldFlags(modes[slot / fieldBatch % arms], layer, false, candidates);
        if (push.flags != expected[slot / fieldBatch % arms])
            return false;
    }

    // One first-use batch then 200 paired observations. Never attribute a
    // delayed timestamp to the current submission or silently drop a pass.
    constexpr unsigned samples = 201;
    double timings[samples][arms]{};
    // Adjacent passes may overlap. Submit just one timed batch per frame.
    // Rotate the order across groups and verify the actual retired name.
    auto armAt = [](unsigned frame) { return (frame % arms + frame / arms) % arms; };
    unsigned retired = 0;
    constexpr unsigned total = samples * arms;
    for (unsigned frame = 0; frame < total + flights && retired < total; ++frame) {
        const auto a = armAt(frame);
        const auto slot = ((frame % flights) * arms + a) * fieldBatch;
        for (unsigned i = 0; i < fieldBatch; ++i)
            pass.ClearTile(rm, slot + i);
        host.RunFrame([&](smvk::RenderGraph& g) {
            auto& eval = PlacementScatterPrograms::AddScatterPass(
                g,
                pass,
                slot,
                {heights.heightsL, eco.weightsL, program.instrsL},
                params.logical,
                names[a]);
            smvk::BufferSyncRequest rw{};
            rw.barrierMasks.accessMask =
                smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite;
            rw.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            for (unsigned i = 1; i < fieldBatch; ++i) {
                eval.AddBufferHint(pass.instanceLogicals[slot + i], rw);
                eval.AddBufferHint(pass.countLogicals[slot + i], rw);
            }
            auto& f = g.PassFrameData<FieldBatchFrame>(eval);
            f.program = a == 0 ? &head.hfProgram : &current.fieldsProgram;
            f.pushes = &pushes[slot];
            eval.SetRecordFn(&RecordFieldBatch);
        });
        const auto record = host.swap->GetRetiredGpuTimings();
        if (record.passes.empty())
            continue;
        const auto expectedArm = armAt(retired);
        const auto& timer = record.passes.front();
        if (record.passes.size() != 1 || timer.name != names[expectedArm] || !timer.valid ||
            !(timer.milliseconds > 0.0)) {
            std::fprintf(stderr,
                         "field timer %u expected %s, got %s (%zu passes)\n",
                         retired,
                         names[expectedArm],
                         timer.name.c_str(),
                         record.passes.size());
            return false;
        }
        timings[retired / arms][expectedArm] = timer.milliseconds / fieldBatch;
        ++retired;
    }
    if (retired != total)
        return false;

    const auto cpu = replay->Run();
    const auto scheduled = replay->Run(PlacementReplay::Backend::Scheduled);
    std::fprintf(stderr,
                 "field candidates=%u CPU reference=%zu scheduled=%zu\n",
                 candidates,
                 cpu.instances.size(),
                 scheduled.instances.size());
    if (!SortedEqual(cpu.instances, EvaluateTile(layer, tile)) || cpu.instances.empty() ||
        cpu.bytes != scheduled.bytes)
        return false;
    bool matched = true;
    for (unsigned slot = 0; slot < slots; ++slot) {
        std::vector<RenderInstance> rows;
        uint32_t lost = 1;
        auto count = pass.DownloadTile(rm, slot, rows, candidates, &lost);
        const char* name = names[slot / fieldBatch % arms];
        if (count != cpu.instances.size() || lost || !SortedEqual(rows, cpu.instances)) {
            std::fprintf(stderr,
                         "field %s slot=%u accepted=%zu overflow=%u mismatch\n",
                         name,
                         slot,
                         rows.size(),
                         lost);
            matched = false;
        }
        // HEAD used native trigonometry. Every candidate shader must pass
        // the additional byte-for-byte contract, including all transforms.
        if (slot / fieldBatch % arms) {
            const auto bytes = replay->EncodeReadback(rows.data(), rows.size(), lost);
            if (!bytes || *bytes != cpu.bytes) {
                size_t offset = 0;
                if (bytes)
                    offset = std::mismatch(
                                 cpu.bytes.begin(), cpu.bytes.end(), bytes->begin(), bytes->end())
                                 .first -
                             cpu.bytes.begin();
                std::fprintf(stderr,
                             "field %s slot=%u %s at byte %zu\n",
                             name,
                             slot,
                             bytes ? "first difference" : "invalid readback",
                             offset);
                matched = false;
            }
        }
    }
    if (!matched)
        return false;
    std::printf("FIELD_WORK %u %zu %u\n", candidates, cpu.instances.size(), fieldBatch);
    for (unsigned i = 0; i < samples; ++i)
        std::printf("FIELD_GPU %u %.9f %.9f %.9f %.9f %.9f\n",
                    i,
                    timings[i][0],
                    timings[i][1],
                    timings[i][2],
                    timings[i][3],
                    timings[i][4]);

    // End-to-end CPU replay, including sorting and encoding. Alternate order.
    using Clock = std::chrono::steady_clock;
    for (unsigned i = 0; i < 10; ++i) {
        double times[2]{};
        for (unsigned k = 0; k < 2; ++k) {
            const unsigned a = (i + k) % 2;
            const auto start = Clock::now();
            const auto result = replay->Run(a ? PlacementReplay::Backend::Scheduled
                                              : PlacementReplay::Backend::Reference);
            times[a] = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            if (result.bytes != cpu.bytes)
                return false;
        }
        std::printf("FIELD_CPU %u %.9f %.9f\n", i, times[0], times[1]);
    }
    params.Destroy(rg);
    heights.Destroy(rg);
    eco.Destroy(rg);
    program.Destroy(rg);
    pass.Destroy(rg);
    return true;
}

} // namespace

bool TestSceneTaskGroups(smvk::ResourceManager&, smvk::RenderGraph&, smvk::Swapchain&);
int TestParticleMotionGpu(smvk::ResourceManager&,
                          smvk::RenderGraph&,
                          smvk::Swapchain&,
                          bool,
                          bool,
                          const char*);

int main(int argc, char** argv) {
    const bool screen =
        argc == 2 && (!std::strcmp(argv[1], "--screen") || !std::strcmp(argv[1], "--bench-screen"));
    const bool motion = argc == 2 && !std::strcmp(argv[1], "--motion");
    const char* packed = argc == 3 && !std::strcmp(argv[1], "--effect-pak") ? argv[2] : nullptr;
    const bool motionBench = argc == 2 && (!std::strcmp(argv[1], "--bench-motion") ||
                                           !std::strcmp(argv[1], "--bench-screen"));
    const bool strictReplay = argc == 2 && std::strcmp(argv[1], "--strict-replay") == 0;
    const bool canopyBench = (argc == 4 || argc == 5) && !std::strcmp(argv[1], "--bench-canopy");
    const bool island = argc == 5 && !std::strcmp(argv[3], "island");
    const bool bench = (island || (argc == 4 && (!std::strcmp(argv[3], "sparse") ||
                                                 !std::strcmp(argv[3], "dense") ||
                                                 !std::strcmp(argv[3], "small")))) &&
                       !std::strcmp(argv[1], "--bench-fields");
    if (argc != 1 && !bench && !strictReplay && !canopyBench && !motion && !motionBench &&
        !packed && !screen) {
        std::fprintf(
            stderr,
            "Usage: PlacementGpuTests [--motion | --effect-pak PAK | --bench-motion | --screen | "
            "--bench-screen | --strict-replay | "
            "--bench-canopy HEAD.spv PAK [CONTROL.pak] | "
            "--bench-fields HEAD.spv "
            "sparse|dense|small|island PAK]\n");
        return 64;
    }
    // Unbuffered progress: stderr survives an abort (stdout block-buffers
    // into a pipe and is lost).
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::fprintf(stderr, "[place-gpu] stage: SDL window...\n");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "[place-gpu] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* window =
        SDL_CreateWindow("placement gpu", 64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
    if (!window) {
        std::fprintf(stderr, "[place-gpu] window failed: %s\n", SDL_GetError());
        return 1;
    }
    if (volkInitialize() != VK_SUCCESS) {
        std::fprintf(stderr, "[place-gpu] volkInitialize failed\n");
        return 1;
    }
    // HEAP-allocated: RenderGraph embeds three Pool objects inline
    // (images/views/buffers, 8192 entries each — megabytes); a stack
    // instance overflows the default 1MB stack (the engine always owns
    // graphs by pointer; the retirement fuzzer documents the same rule
    // for its ::tour::WorldPage).
    std::fprintf(stderr, "[place-gpu] stage: ResourceManager + swapchain...\n");
    smvk::ResourceManager rm(window);
    smvk::Swapchain swap(rm,
                         window,
                         bench || canopyBench || motionBench ? smvk::PresentMode::Immediate
                                                             : smvk::PresentMode::Fifo);
    auto rgPtr = std::make_unique<smvk::RenderGraph>(rm);
    smvk::RenderGraph& rg = *rgPtr;
    GpuHost host{window, &rm, &swap, &rg};
    std::fprintf(stderr, "[place-gpu] stage: host up\n");

    if (motion || motionBench || screen || packed)
        return TestParticleMotionGpu(rm, rg, swap, motionBench, screen, packed);
    if (canopyBench) {
        Check(BenchmarkCanopy(host, argv[2], argv[3], argc == 5 ? argv[4] : nullptr),
              "gpu.canopy-benchmark");
        return g_failures ? 1 : 0;
    }
    if (bench) {
        Check(BenchmarkFields(host,
                              argv[2],
                              !std::strcmp(argv[3], "dense"),
                              !std::strcmp(argv[3], "small"),
                              island ? argv[4] : nullptr),
              "gpu.field-benchmark");
        return g_failures ? 1 : 0;
    }

    if (!strictReplay)
        Check(TestSceneTaskGroups(rm, rg, swap), "gpu.scene-task-groups");

    // The pass under test: 4 slots, a 4096-instance capacity (well above
    // every parity tile's accepted count — overflow stays 0 here).
    std::fprintf(stderr, "[place-gpu] stage: pass create\n");
    ::tour::PlacementPass pass;
    ::tour::PlacementPassDesc desc{};
    desc.maxInstancesPerTile = 4096;
    desc.maxTiles = 4;
    bool ok = pass.Ensure(rm, rg, desc);
    Check(ok && pass.Valid(), "gpu.pass-create");

    // Mesh + heightfield scatter kernels (the grid kernel lives on
    // pass.tileProgram via EnsureShaders).
    ::tour::PlacementScatterPrograms scatter;
    ok = scatter.Ensure(rm);
    Check(ok && scatter.Valid(), "gpu.scatter-programs");

    // =====================================================================
    // 1) Grid kernel parity — a COMPOUND program (noise octaves, power,
    //    remap, smoothstep — the actual graph SSA, not a Const shortcut)
    //    plus a non-unit densityScale (the contract order
    //    q = ::tour::QuantizeDensity(d * densityScale) must hold).
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: grid parity\n");
    {
        ::tour::GridDomain grid = MakeGrid(glm::vec3(10.0f, 2.0f, 30.0f), 16);
        auto lb = MakeLayer(7, 0.45f, 1500); // density field replaced below
        BuildGridCompoundProgram(lb.program);
        lb.config.densityScale = 1.4f;
        lb.domainKind = ::tour::DomainKind::Grid;
        lb.grid = &grid;
        ::tour::Prototype a;
        a.weight = 2.0f;
        ::tour::Prototype b;
        b.weight = 1.0f;
        ::tour::Prototype c;
        c.weight = 1.0f;
        lb.prototypes.add(a);
        lb.prototypes.add(b);
        lb.prototypes.add(c);
        const ::tour::TileID tile{1, 2, 3};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() > 0 && oracle.size() < 1500, "gpu.grid-oracle-shape");

        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.grid-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoView ecoView{}; // this program reads no mask

        pass.ClearTile(rm, 0);
        ::tour::PlacementTilePush push;
        ok = ::tour::PlacementPass::BuildTilePush(lb,
                                                  tile,
                                                  view,
                                                  ecoView,
                                                  pass.TileInstancesAddress(rm, 0),
                                                  pass.TileCountAddress(rm, 0),
                                                  push);
        Check(ok, "gpu.grid-push-built");
        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = pass.AddEvalPass(g, 0, "PlacementEvalGrid");
            PlacementEvalFrame& frame = g.PassFrameData<PlacementEvalFrame>(eval);
            frame.pass = &pass;
            frame.push = push;
            eval.SetRecordFn(&RecordPlacementEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t n = pass.DownloadTile(rm, 0, gpu, 4096, &overflow);
        Check(n == oracle.size(), "gpu.grid-count-parity");
        Check(overflow == 0, "gpu.grid-no-overflow");
        Check(SortedEqual(gpu, oracle), "gpu.grid-multiset-parity");
        Check(n > 0, "gpu.grid-nonempty");
    }

    // =====================================================================
    // 2) Mesh-surface scatter parity — a FOLDED mesh (normals vary per
    //    candidate, so SlopeMask actually gates) under a slope*noise
    //    compound program.
    // =====================================================================
    ::tour::PlacementMeshGpu meshGpu;
    {
        ::tour::PlacementMeshData mesh;
        // Folded quad: two triangles with clearly different normals.
        mesh.positions = {glm::vec3(0, 0, 0),
                          glm::vec3(4, 2.5f, 0),
                          glm::vec3(0, 0, 4),
                          glm::vec3(4, 2.5f, 0),
                          glm::vec3(4, 0, 4),
                          glm::vec3(0, 0, 4)};
        mesh.normals = {glm::vec3(0, 0.6f, 0.8f),
                        glm::vec3(0, 0.6f, 0.8f),
                        glm::vec3(0, 0.6f, 0.8f),
                        glm::vec3(0, 0.89f, 0.45f),
                        glm::vec3(0, 0.89f, 0.45f),
                        glm::vec3(0, 0.89f, 0.45f)};
        mesh.uvs = {glm::vec2(0, 0),
                    glm::vec2(1, 0),
                    glm::vec2(0, 1),
                    glm::vec2(1, 0),
                    glm::vec2(1, 1),
                    glm::vec2(0, 1)};
        mesh.indices = {0, 1, 2, 3, 4, 5};
        ok = meshGpu.Upload(rm, rg, mesh);
        Check(ok && meshGpu.Valid(), "gpu.mesh-upload");

        auto lb = MakeLayer(8, 0.6f, 800);
        BuildMeshCompoundProgram(lb.program);
        lb.domainKind = ::tour::DomainKind::MeshSurface;
        lb.mesh = &mesh;
        ::tour::Prototype a;
        a.weight = 1.0f;
        ::tour::Prototype b;
        b.weight = 3.0f;
        lb.prototypes.add(a);
        lb.prototypes.add(b);
        const ::tour::TileID tile{-2, 0, 5};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() > 0, "gpu.mesh-oracle-nonempty");

        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.mesh-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoView ecoView{}; // this program reads no mask

        ::tour::PlacementParamsGpu paramsGpu;
        ::tour::PlacementDomainParams prm;
        ::tour::ScatterBDAs bdas = meshGpu.Addresses(rm);
        ok = FillScatterParams(lb, view, ecoView, bdas, prm);
        Check(ok && prm.domainKind == ::tour::kPlacementScatterDomain_Mesh,
              "gpu.mesh-params-filled");
        ok = paramsGpu.Upload(rm, rg, prm);
        Check(ok, "gpu.mesh-params-uploaded");

        pass.ClearTile(rm, 1);
        ::tour::PlacementScatterPush push;
        BuildScatterPush(lb,
                         tile,
                         pass.TileInstancesAddress(rm, 1),
                         pass.TileCountAddress(rm, 1),
                         paramsGpu.Address(rm),
                         push);
        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = ::tour::PlacementScatterPrograms::AddScatterPass(
                g, pass, 1, meshGpu.ReadLogicals(), paramsGpu.logical, "PlacementScatterMesh");
            ScatterEvalFrame& frame = g.PassFrameData<ScatterEvalFrame>(eval);
            frame.program = &scatter.meshProgram;
            frame.push = push;
            eval.SetRecordFn(&RecordScatterEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t n = pass.DownloadTile(rm, 1, gpu, 4096, &overflow);
        Check(n == oracle.size(), "gpu.mesh-count-parity");
        Check(overflow == 0, "gpu.mesh-no-overflow");
        Check(SortedEqual(gpu, oracle), "gpu.mesh-multiset-parity");
    }

    // =====================================================================
    // 3) Heightfield scatter parity — the meadow stack (altitude band *
    //    slope * noise, remapped) over real terrain: heights AND normals
    //    vary per candidate, so AltitudeMask and SlopeMask both gate.
    // =====================================================================
    ::tour::PlacementHeightfieldGpu hfGpu;
    {
        ::tour::HeightfieldData hf;
        hf.width = 9;
        hf.height = 9;
        hf.origin = glm::vec3(100.0f, 0.0f, 200.0f);
        hf.spacing = glm::vec2(2.0f, 2.0f);
        hf.heights.resize(81);
        for (uint32_t z = 0; z < 9; ++z)
            for (uint32_t x = 0; x < 9; ++x)
                hf.heights[z * 9 + x] =
                    3.0f * float(x) - 1.5f * float(z) +
                    2.0f * ::tour::ValueNoise2D(float(x) * 0.3f, float(z) * 0.3f, 42);
        ::tour::HeightfieldDomain hdom;
        hdom.field = &hf;
        hdom.extentMin = glm::vec2(100.0f, 200.0f);
        hdom.extentMax = glm::vec2(116.0f, 216.0f);
        ok = hfGpu.Upload(rm, rg, hf);
        Check(ok && hfGpu.Valid(), "gpu.hf-upload");

        auto lb = MakeLayer(9, 0.5f, 900);
        BuildHfCompoundProgram(lb.program);
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.heightfield = &hdom;
        ::tour::Prototype a;
        a.weight = 1.0f;
        ::tour::Prototype b;
        b.weight = 1.0f;
        ::tour::Prototype c;
        c.weight = 2.0f;
        lb.prototypes.add(a);
        lb.prototypes.add(b);
        lb.prototypes.add(c);
        const ::tour::TileID tile{0, -3, -6};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() > 0 && oracle.size() < 900, "gpu.hf-oracle-shape");

        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.hf-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoView ecoView{}; // this program reads no mask

        ::tour::PlacementParamsGpu paramsGpu;
        ::tour::PlacementDomainParams prm;
        ::tour::ScatterBDAs bdas{};
        bdas.heights = hfGpu.Address(rm);
        ok = FillScatterParams(lb, view, ecoView, bdas, prm);
        Check(ok && prm.domainKind == ::tour::kPlacementScatterDomain_Heightfield,
              "gpu.hf-params-filled");
        ok = paramsGpu.Upload(rm, rg, prm);
        Check(ok, "gpu.hf-params-uploaded");

        pass.ClearTile(rm, 2);
        ::tour::PlacementScatterPush push;
        BuildScatterPush(lb,
                         tile,
                         pass.TileInstancesAddress(rm, 2),
                         pass.TileCountAddress(rm, 2),
                         paramsGpu.Address(rm),
                         push);
        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = ::tour::PlacementScatterPrograms::AddScatterPass(
                g, pass, 2, {hfGpu.heightsL}, paramsGpu.logical, "PlacementScatterHf");
            ScatterEvalFrame& frame = g.PassFrameData<ScatterEvalFrame>(eval);
            frame.program = &scatter.hfProgram;
            frame.push = push;
            eval.SetRecordFn(&RecordScatterEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t n = pass.DownloadTile(rm, 2, gpu, 4096, &overflow);
        Check(n == oracle.size(), "gpu.hf-count-parity");
        Check(overflow == 0, "gpu.hf-no-overflow");
        Check(SortedEqual(gpu, oracle), "gpu.hf-multiset-parity");
        // Same production compute pipeline, now fed by a curved path with
        // varying lateral offsets. Its outer spans cross the tile boundary.
        tour::PlacementSpline spline;
        tour::SplineAsset curve{{{98, 0, 204}, {104, 0, 205}, {109, 0, 212}, {118, 0, 207}}};
        const std::array<float, 4> offsets{0, 1, 2, 1};
        Check(
            spline.Build(
                curve,
                offsets,
                {.spread = 0.6f, .lift = -0.25f, .band = 0.55f, .bothSides = true, .align = true}),
            "gpu.spline-build");
        lb.spline = &spline;
        lb.program.instrs = {tour::OpConst(1.f)};
        lb.program.acceptIndex = 0;
        lb.config.densityScale = 1.f;
        oracle = tour::EvaluateTile(lb, tile);
        Check(!oracle.empty() && oracle.size() < 900, "gpu.spline-tile-clip");
        Check(prog.Upload(rm, rg, lb, 1) &&
                  FillScatterParams(lb, prog.View(rm), ecoView, bdas, prm) &&
                  paramsGpu.Upload(rm, rg, prm, lb.spline),
              "gpu.spline-upload");
        pass.ClearTile(rm, 2);
        BuildScatterPush(lb,
                         tile,
                         pass.TileInstancesAddress(rm, 2),
                         pass.TileCountAddress(rm, 2),
                         paramsGpu.Address(rm),
                         push);
        tour::PlacementWorldRuntime::SplineField field;
        Check(field.Create(rm, rg), "gpu.spline-field");
        host.RunFrame([&](smvk::RenderGraph& g) {
            field.Rasterize(g, scatter.hfProgram, paramsGpu.logical, push);
            smvk::RenderPass& eval = tour::PlacementScatterPrograms::AddScatterPass(
                g, pass, 2, {hfGpu.heightsL}, paramsGpu.logical, "PlacementScatterSpline");
            field.Hint(eval, false);
            ScatterEvalFrame& frame = g.PassFrameData<ScatterEvalFrame>(eval);
            frame.program = &scatter.hfProgram;
            frame.push = push;
            eval.SetRecordFn(&RecordScatterEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();
        gpu.clear();
        const auto splineCount = pass.DownloadTile(rm, 2, gpu, 4096, &overflow);
        Check(splineCount == oracle.size() && overflow == 0, "gpu.spline-count-parity");
        Check(SortedEqual(gpu, oracle), "gpu.spline-multiset-parity");
        field.Destroy(rg);
    }

    // =====================================================================
    // Painted point-cloud source -> GPU candidate -> common field/prototype
    // evaluator -> instance buffer (same CPU oracle/stable IDs).
    // Intentionally set layer candidates below point count: point-cloud
    // sources never silently truncate their authored input.
    // =====================================================================
    ::tour::PlacementPointCloudGpu cloudGpu;
    {
        ::tour::PlacementPointCloudData cloud;
        for (uint32_t i = 0; i < 48; ++i) {
            cloud.positions.push_back(
                glm::vec3(float(i % 8) * 2.0f, 1.0f + float(i % 3), float(i / 8) * 2.0f));
            cloud.normals.push_back(i % 2 ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0));
        }
        ok = cloudGpu.Upload(rm, rg, cloud);
        Check(ok && cloudGpu.Valid(), "gpu.cloud-upload");

        auto lb = MakeLayer(20, 0.6f, 12);
        lb.domainKind = ::tour::DomainKind::PointCloud;
        lb.pointCloud = &cloud;
        const ::tour::TileID tile{1, 0, -2};
        cloud.tile = tile;
        ::tour::Prototype p0;
        p0.weight = 1.0f;
        ::tour::Prototype p1;
        p1.weight = 3.0f;
        lb.prototypes.add(p0);
        lb.prototypes.add(p1);
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(!oracle.empty() && oracle.size() <= 48, "gpu.cloud-oracle");
        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.cloud-field-upload");
        ::tour::PlacementParamsGpu paramsGpu;
        ::tour::PlacementDomainParams params;
        const ::tour::ScatterBDAs bdas = cloudGpu.Addresses(rm);
        ok = FillScatterParams(lb, prog.View(rm), ::tour::PlacementEcoView{}, bdas, params);
        Check(ok && params.domainKind == ::tour::kPlacementScatterDomain_PointCloud &&
                  params.vertCount == 48 && (params.flags & ::tour::kPlacementFlag_HasNormals),
              "gpu.cloud-params");
        Check(paramsGpu.Upload(rm, rg, params), "gpu.cloud-params-upload");
        pass.ClearTile(rm, 3);
        ::tour::PlacementScatterPush push{};
        BuildScatterPush(lb,
                         tile,
                         pass.TileInstancesAddress(rm, 3),
                         pass.TileCountAddress(rm, 3),
                         paramsGpu.Address(rm),
                         push);
        Check(push.candidateCount == 48, "gpu.cloud-point-count-dispatch");
        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval =
                ::tour::PlacementScatterPrograms::AddScatterPass(g,
                                                                 pass,
                                                                 3,
                                                                 cloudGpu.ReadLogicals(),
                                                                 paramsGpu.logical,
                                                                 "PlacementScatterPaintedPoints");
            ScatterEvalFrame& frame = g.PassFrameData<ScatterEvalFrame>(eval);
            frame.program = &scatter.pointProgram;
            frame.push = push;
            eval.SetRecordFn(&RecordScatterEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();
        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t count = pass.DownloadTile(rm, 3, gpu, 4096, &overflow);
        Check(count == oracle.size(), "gpu.cloud-count-parity");
        Check(overflow == 0, "gpu.cloud-no-overflow");
        Check(SortedEqual(gpu, oracle), "gpu.cloud-multiset-parity");
    }

    // =====================================================================
    // 4) The capacity guard: tiny capacity under full density. The raw
    //    count grows past capacity, overflow counts EVERY dropped
    //    accepted candidate, the readback clamps, and the survivors are
    //    an arbitrary subset of the oracle's multiset (nothing outside
    //    the buffer is ever touched).
    // =====================================================================
    {
        ::tour::PlacementPass tiny;
        ::tour::PlacementPassDesc tinyDesc{};
        tinyDesc.maxInstancesPerTile = 64; // << 512 candidates
        tinyDesc.maxTiles = 1;
        ok = tiny.Ensure(rm, rg, tinyDesc);
        Check(ok && tiny.Valid(), "gpu.tiny-pass-create");

        ::tour::GridDomain grid = MakeGrid(glm::vec3(0.0f, 0.0f, 0.0f), 8);
        auto lb = MakeLayer(10, 1.0f, 512); // full density: all accepted
        lb.domainKind = ::tour::DomainKind::Grid;
        lb.grid = &grid;
        ::tour::Prototype a;
        a.weight = 1.0f;
        lb.prototypes.add(a);
        const ::tour::TileID tile{4, 0, 4};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() == 512, "gpu.tiny-oracle-full");

        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.tiny-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoView ecoView{};

        tiny.ClearTile(rm, 0);
        ::tour::PlacementTilePush push;
        ok = ::tour::PlacementPass::BuildTilePush(lb,
                                                  tile,
                                                  view,
                                                  ecoView,
                                                  tiny.TileInstancesAddress(rm, 0),
                                                  tiny.TileCountAddress(rm, 0),
                                                  push);
        Check(ok, "gpu.tiny-push-built");
        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = tiny.AddEvalPass(g, 0, "PlacementEvalOverflow");
            PlacementEvalFrame& frame = g.PassFrameData<PlacementEvalFrame>(eval);
            frame.pass = &tiny;
            frame.push = push;
            eval.SetRecordFn(&RecordPlacementEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 0;
        const uint32_t n = tiny.DownloadTile(rm, 0, gpu, 4096, &overflow);
        Check(n == 64, "gpu.tiny-count-clamped-to-capacity");
        Check(overflow == 512 - 64, "gpu.tiny-overflow-counts-drops");
        Check(SortedSubset(gpu, oracle), "gpu.tiny-survivors-subset");
    }

    // =====================================================================
    // 5) The constraint trio: scatter + build/elect/kill in ONE frame;
    //    the survivors match the CPU ::tour::ApplyMinDistance (bounded-volume
    //    grid path, the same ::tour::ConstraintVolumeForLayer inputs).
    // =====================================================================
    {
        ::tour::PlacementConstraint con;
        ok = con.Create(rm, rg);
        Check(ok && con.Valid(), "gpu.con-create");
        ok = con.EnsureShaders(rm);
        Check(ok && con.ShadersValid(), "gpu.con-shaders");

        ::tour::GridDomain grid = MakeGrid(glm::vec3(-32.0f, 0.0f, -32.0f), 32);
        auto lb = MakeLayer(11, 0.9f, 1024);
        lb.domainKind = ::tour::DomainKind::Grid;
        lb.grid = &grid;
        lb.config.minSpacing = 4.0f;
        ::tour::Prototype a;
        a.weight = 1.0f;
        ::tour::Prototype b;
        b.weight = 1.0f;
        lb.prototypes.add(a);
        lb.prototypes.add(b);
        const ::tour::TileID tile{2, 0, 2};
        // Oracle A: pre-constraint (the scatter stage's parity target).
        auto lbNoCon = lb;
        lbNoCon.config.minSpacing = 0.0f;
        std::vector<::tour::RenderInstance> oracleAll = ::tour::EvaluateTile(lbNoCon, tile);
        // Oracle B: post-constraint survivors (the trio's parity target).
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() > 0 && oracle.size() < oracleAll.size(), "gpu.con-oracle-thins");

        // Constraint params: the SAME volume derivation the CPU used.
        ::tour::ConstraintVolume vol = ::tour::ConstraintVolumeForLayer(lb);
        ::tour::PlacementConParams conPrm;
        ok = ::tour::PlacementConstraint::FillConParams(lb, tile, vol, conPrm);
        Check(ok, "gpu.con-params-filled");
        con.UploadParams(rm, conPrm);
        con.Clear(rm); // head/next/flag2 zeroed (tile-gen cadence only)

        pass.ClearTile(rm, 3);
        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.con-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoView ecoView{};
        ::tour::PlacementTilePush push;
        ok = ::tour::PlacementPass::BuildTilePush(lb,
                                                  tile,
                                                  view,
                                                  ecoView,
                                                  pass.TileInstancesAddress(rm, 3),
                                                  pass.TileCountAddress(rm, 3),
                                                  push);
        Check(ok, "gpu.con-scatter-push");

        const uint64_t instBda = pass.TileInstancesAddress(rm, 3);
        const uint64_t countBda = pass.TileCountAddress(rm, 3);
        ::tour::PlacementConPush conPush;
        ::tour::PlacementConstraint::BuildConPush(instBda,
                                                  con.HeadAddress(rm),
                                                  con.NextAddress(rm),
                                                  con.Flag2Address(rm),
                                                  con.ParamsAddress(rm),
                                                  countBda,
                                                  conPush);

        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = pass.AddEvalPass(g, 3, "PlacementEvalCon");
            PlacementEvalFrame& evalFrame = g.PassFrameData<PlacementEvalFrame>(eval);
            evalFrame.pass = &pass;
            evalFrame.push = push;
            eval.SetRecordFn(&RecordPlacementEval);
            // Dispatch width: candidateCount (the CPU-known upper bound —
            // every candidate produces at most one instance; con threads
            // past the live count early out). No count readback on the
            // frame path.
            const uint32_t width = lb.config.candidatesPerTile;
            smvk::RenderPass& build = ::tour::PlacementConstraint::AddBuildPass(
                g, con, pass.instanceLogicals[3], pass.countLogicals[3]);
            ConstraintFrame& buildFrame = g.PassFrameData<ConstraintFrame>(build);
            buildFrame.program = &con.buildProgram;
            buildFrame.push = conPush;
            buildFrame.width = width;
            build.SetRecordFn(&RecordConstraint);
            smvk::RenderPass& elect = ::tour::PlacementConstraint::AddElectPass(
                g, con, pass.instanceLogicals[3], pass.countLogicals[3], con.flag2Logical);
            ConstraintFrame& electFrame = g.PassFrameData<ConstraintFrame>(elect);
            electFrame.program = &con.electProgram;
            electFrame.push = conPush;
            electFrame.width = width;
            elect.SetRecordFn(&RecordConstraint);
            smvk::RenderPass& kill = ::tour::PlacementConstraint::AddKillPass(
                g, con, pass.instanceLogicals[3], pass.countLogicals[3], con.flag2Logical);
            ConstraintFrame& killFrame = g.PassFrameData<ConstraintFrame>(kill);
            killFrame.program = &con.killProgram;
            killFrame.push = conPush;
            killFrame.width = width;
            kill.SetRecordFn(&RecordConstraint);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t n = pass.DownloadTile(rm, 3, gpu, 4096, &overflow);
        Check(overflow == 0 && n == oracleAll.size(), "gpu.con-scatter-count-parity");
        Check(SortedEqual(gpu, oracleAll), "gpu.con-scatter-multiset-parity");

        // flag2[slot].y = alive; read back the live slice only.
        std::vector<uint32_t> flags(size_t(n) * 2, 0);
        ok = rm.DownloadDataFromBuffer(con.flag2Buffer, flags.data(), sizeof(uint32_t) * 2 * n);
        Check(ok, "gpu.con-flag2-readback");

        // Elect-stage isolation: the CPU elect mirror (winner per cell,
        // argmax (priority, tie -> smaller candidateIndex)) over the GPU's
        // own instances must produce EXACTLY the flag2.x set. Diverging
        // here means the build/elect kernels disagree; agreeing here pins
        // any survivor diff on the kill kernel.
        {
            std::vector<uint32_t> gpuElected;
            for (uint32_t i = 0; i < n; ++i)
                if (flags[size_t(i) * 2] != 0)
                    gpuElected.push_back(i);
            std::unordered_map<uint64_t, uint32_t> cellWinner; // cell -> slot
            auto cellKey = [&](const glm::vec3& p) -> uint64_t {
                const int64_t cx = (int64_t)std::floor((p.x - vol.origin.x) / vol.spacing);
                const int64_t cy = (int64_t)std::floor((p.y - vol.origin.y) / vol.spacing);
                const int64_t cz = (int64_t)std::floor((p.z - vol.origin.z) / vol.spacing);
                return (uint64_t(cz) * vol.dimY + uint64_t(cy)) * vol.dimX + uint64_t(cx);
            };
            for (uint32_t i = 0; i < n; ++i) {
                const uint64_t k = cellKey(gpu[i].position);
                auto it = cellWinner.find(k);
                if (it == cellWinner.end()) {
                    cellWinner[k] = i;
                    continue;
                }
                const uint32_t j = it->second;
                const uint64_t pi = ::tour::PriorityOf(::tour::MakeStableID(
                    lb.program.graphSeed, lb.program.nodeId, tile, 0, gpu[i].customB));
                const uint64_t pj = ::tour::PriorityOf(::tour::MakeStableID(
                    lb.program.graphSeed, lb.program.nodeId, tile, 0, gpu[j].customB));
                if (pi > pj || (pi == pj && gpu[i].customB < gpu[j].customB))
                    it->second = i;
            }
            std::vector<uint32_t> cpuElected;
            cpuElected.reserve(cellWinner.size());
            for (auto& [k, slotIdx] : cellWinner)
                cpuElected.push_back(slotIdx);
            std::sort(gpuElected.begin(), gpuElected.end());
            std::sort(cpuElected.begin(), cpuElected.end());
            bool sameElected = gpuElected.size() == cpuElected.size();
            if (sameElected)
                for (size_t i = 0; i < gpuElected.size(); ++i)
                    if (gpuElected[i] != cpuElected[i]) {
                        sameElected = false;
                        break;
                    }
            Check(sameElected, "gpu.con-elect-mask-parity");
            if (!sameElected) {
                std::fprintf(stderr,
                             "[place-gpu] elect sets differ: gpu %zu cpu %zu"
                             " (n=%u)\n",
                             gpuElected.size(),
                             cpuElected.size(),
                             n);
                // Build-stage isolation: walk the GPU lists (head/next
                // readback) per cell and compare membership against the
                // CPU cell map. A missing list member explains a
                // same-size/different-winner elect diff.
                std::vector<uint32_t> head(vol.dimX * vol.dimY * vol.dimZ, 0xFFFFFFFFu);
                if (rm.DownloadDataFromBuffer(
                        con.headBuffer, head.data(), head.size() * sizeof(uint32_t))) {
                    std::vector<uint32_t> nextBuf(n, 0);
                    if (rm.DownloadDataFromBuffer(
                            con.nextBuffer, nextBuf.data(), n * sizeof(uint32_t))) {
                        // CPU cell -> slots map.
                        std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
                        for (uint32_t i = 0; i < n; ++i)
                            cells[cellKey(gpu[i].position)].push_back(i);
                        size_t cellsWithDiff = 0;
                        for (auto& [k, members] : cells) {
                            std::vector<uint32_t> walk;
                            for (uint32_t m = head[k]; m != 0xFFFFFFFFu; m = nextBuf[m]) {
                                walk.push_back(m);
                                if (walk.size() > n)
                                    break; // cycle guard
                            }
                            std::sort(walk.begin(), walk.end());
                            std::vector<uint32_t> sorted = members;
                            std::sort(sorted.begin(), sorted.end());
                            if (walk != sorted) {
                                if (++cellsWithDiff <= 3)
                                    std::fprintf(stderr,
                                                 "[place-gpu] build list"
                                                 " diff at cell %llu: list %zu members %zu"
                                                 " (first list %u first member %u)\n",
                                                 (unsigned long long)k,
                                                 walk.size(),
                                                 sorted.size(),
                                                 walk.empty() ? ~0u : walk.front(),
                                                 sorted.empty() ? ~0u : sorted.front());
                            }
                        }
                        std::fprintf(stderr,
                                     "[place-gpu] build cells with"
                                     " membership diff: %zu / %zu\n",
                                     cellsWithDiff,
                                     cells.size());
                    }
                }
            }
        }

        std::vector<::tour::RenderInstance> survivors;
        survivors.reserve(n);
        for (uint32_t i = 0; i < n; ++i)
            if (flags[size_t(i) * 2 + 1] != 0)
                survivors.push_back(gpu[i]);

        // Constraint parity, stage 2: re-run the CPU oracle's
        // ::tour::ApplyMinDistance over the GPU's OWN scatter output (the same
        // input BITS — the GPU positions may differ from the CPU oracle's
        // by a last-ULP, which legitimately flips near-threshold distance
        // and cell-boundary decisions; the constraint CONTRACT is that
        // the kernels implement the same algorithm, so with identical
        // input the survivor sets must match EXACTLY, integer-identical).
        // ::tour::ApplyMinDistance's tie-break is "smaller VECTOR index wins",
        // which equals "smaller candidate index" only in candidate order
        // (::tour::EvaluateTile's contract) — the GPU slot order is
        // atomic-arbitrary, so the mirror is sorted by customB first.
        std::vector<::tour::RenderInstance> mirror = gpu;
        std::sort(mirror.begin(),
                  mirror.end(),
                  [](const ::tour::RenderInstance& l, const ::tour::RenderInstance& r) {
                      return l.customB < r.customB;
                  });
        std::vector<::tour::StableID> mirrorIds;
        mirrorIds.reserve(mirror.size());
        for (const ::tour::RenderInstance& r : mirror)
            mirrorIds.push_back(
                ::tour::MakeStableID(lb.program.graphSeed, lb.program.nodeId, tile, 0, r.customB));
        ::tour::ApplyMinDistance(mirror, mirrorIds, lb.config.minSpacing, vol);
        Check(survivors.size() == mirror.size(), "gpu.con-survivor-count-parity");
        Check(SortedEqual(survivors, mirror), "gpu.con-survivor-multiset-parity");
        // And the oracle's own survivor count over its own output stays
        // in the same regime (guards against a volume-derivation drift
        // between the two paths — same ::tour::ConstraintVolumeForLayer inputs).
        Check(oracle.size() > 0 && oracle.size() < oracleAll.size(), "gpu.con-oracle-regime");
    }

    // The shared fabricated render-view slab (sections 6+8): one view,
    // identity matrices, an inward half-tile frustum box.
    smvk::Holder<smvk::BufferHandle> viewSlab;
    smvk::LogicalBufferHandle viewSlabL{};
    {
        glm::mat4 ident(1.0f);
        std::vector<float> viewBytes(64); // 256B = one RenderView (floats)
        auto putMat = [&](size_t base, const glm::mat4& m) {
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    viewBytes[base + c * 4 + r] = m[c][r];
        };
        putMat(0, ident);  // m_viewProjectionMatrix
        putMat(16, ident); // m_inverseViewProjectionMatrix
        const glm::vec4 planes[6] = {glm::vec4(1, 0, 0, 4),
                                     glm::vec4(-1, 0, 0, 36),
                                     glm::vec4(0, 1, 0, 100),
                                     glm::vec4(0, -1, 0, 100),
                                     glm::vec4(0, 0, 1, 4),
                                     glm::vec4(0, 0, -1, 36)};
        for (int pl = 0; pl < 6; ++pl)
            for (int k = 0; k < 4; ++k)
                viewBytes[32 + pl * 4 + k] = planes[pl][k];
        viewSlab = rm.CreateBuffer(
            sizeof(float) * viewBytes.size(), smvk::BufferType_Storage, "placement test view slab");
        Check(!viewSlab.empty(), "gpu.vis-view-slab");
        viewSlabL = rg.AddExternalBuffer(viewSlab, "placement test view slab");
        Check(!viewSlabL.empty(), "gpu.vis-view-logical");
        rm.UploadDataToBuffer(viewSlab,
                              viewBytes.data(),
                              sizeof(float) * viewBytes.size(),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead,
                              0,
                              0);
    }

    // =====================================================================
    // 6) The PR03 visible chain (cull -> prefix -> scatter -> drawbuild):
    //    three prototypes with DISTINCT cooked bounds + a species draw
    //   distance on the middle one, a fabricated frustum covering half
    //    the tile — readback the bins, the visible list and the indirect
    //    commands and compare against a CPU mirror over the GPU's OWN
    //    scatter bits (the same instance set, the same sphere/planes
    //    math). This is the nonzero-firstInstance contract too: bin p's
    //    draw range [offsets[p], offsets[p]+counts[p]) must contain
    //    exactly proto p's visible slots (what the VS walks via
    //    SV_InstanceID).
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: visible chain\n");
    for (bool fade : {false, true}) {
        ::tour::PlacementCullPrograms cullProgs;
        ok = cullProgs.Ensure(rm);
        Check(ok && cullProgs.Valid(), "gpu.vis-programs");

        ::tour::PlacementPass pass2;
        ::tour::PlacementPassDesc desc2{};
        desc2.maxInstancesPerTile = 4096;
        desc2.maxTiles = 1;
        ok = pass2.Ensure(rm, rg, desc2);
        Check(ok && pass2.Valid(), "gpu.vis-pass-create");
        ::tour::PlacementVisibleSet vis;
        ok = vis.Create(rm, rg, 4096);
        Check(ok && vis.Valid(), "gpu.vis-set-create");

        // The layer: full density (deterministic population), FOUR
        // prototypes with distinct cooked spheres; proto 1 has a 12m
        // species draw distance (the camera sits at the tile corner).
        // Proto 3 carries WEIGHT ZERO - the generator never picks it, so
        // its bin is the ZERO-VISIBLE-INSTANCE regression: the command
        // must still be written COMPLETE (its static halves from the
        // push table, instanceCount 0) - a no-op draw, never garbage.
        ::tour::GridDomain grid = MakeGrid(glm::vec3(0.0f, 0.0f, 0.0f), 16);
        auto lb = MakeLayer(12, 1.0f, 1024);
        lb.domainKind = ::tour::DomainKind::Grid;
        lb.grid = &grid;
        ::tour::Prototype pa;
        pa.weight = 1.0f;
        pa.boundsMin = glm::vec3(-0.5f, 0.0f, -0.5f);
        pa.boundsMax = glm::vec3(0.5f, 1.0f, 0.5f);
        ::tour::Prototype pb;
        pb.weight = 1.0f;
        pb.boundsMin = glm::vec3(-1.0f, 0.0f, -1.0f);
        pb.boundsMax = glm::vec3(1.0f, 3.0f, 1.0f);
        // At the corner of this sparse 64 m grid the 12 m reference has
        // too few sites in its outer fifth to exercise a density fade.
        pb.maxDrawDistance = fade ? 30.f : 12.f;
        ::tour::Prototype pc;
        pc.weight = 1.0f;
        pc.boundsMin = glm::vec3(-2.0f, -2.0f, -2.0f);
        pc.boundsMax = glm::vec3(2.0f, 2.0f, 2.0f);
        ::tour::Prototype pd;
        pd.weight = 0.0f; // never picked: bin 3 stays empty
        pd.boundsMin = glm::vec3(-0.25f, 0.0f, -0.25f);
        pd.boundsMax = glm::vec3(0.25f, 0.5f, 0.25f);
        lb.prototypes.add(pa);
        lb.prototypes.add(pb);
        lb.prototypes.add(pc);
        lb.prototypes.add(pd);
        const ::tour::TileID tile{1, 0, 1};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() == 1024, "gpu.vis-oracle-full");

        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.vis-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoView ecoView{};

        pass2.ClearTile(rm, 0);
        ::tour::PlacementTilePush push;
        ok = ::tour::PlacementPass::BuildTilePush(lb,
                                                  tile,
                                                  view,
                                                  ecoView,
                                                  pass2.TileInstancesAddress(rm, 0),
                                                  pass2.TileCountAddress(rm, 0),
                                                  push);
        Check(ok, "gpu.vis-scatter-push");

        ::tour::PlacementCullPush cullPush;
        // The prototype table (fake mesh geometry: proto i draws 300
        // indices at firstIndex i*64) is a BDA buffer the kernels read.
        ::tour::PlacementIndirectCmd seeds[4] = {};
        for (int i = 0; i < 4; ++i) {
            seeds[i].indexCount = 300;
            seeds[i].firstIndex = uint32_t(i) * 64;
            seeds[i].vertexOffset = 0;
        }
        ProtoTableUpload table = MakeProtoTable(rm, rg, lb, seeds, 4);
        FillCullPush(lb,
                     pass2.TileInstancesAddress(rm, 0),
                     pass2.TileCountAddress(rm, 0),
                     vis.MaskAddress(rm),
                     vis.BinsAddress(rm),
                     0 /* no constraint tile: skip alive */,
                     rm.GetBufferDeviceAddress(viewSlab),
                     0,
                     table.BDA(rm),
                     4,
                     glm::vec3(0, 5, 0),
                     ::tour::kPlacementCullFrustum | ::tour::kPlacementCullDistance |
                         (fade ? ::tour::kPlacementCullDistanceFade : 0u),
                     cullPush);
        Check(cullPush.protoCount == 4 && cullPush.protoTable == table.BDA(rm),
              "gpu.vis-cull-push-filled");
        ::tour::PlacementScatterVisPush scPush{};
        scPush.instances = pass2.TileInstancesAddress(rm, 0);
        scPush.count = pass2.TileCountAddress(rm, 0);
        scPush.mask = vis.MaskAddress(rm);
        scPush.bins = vis.BinsAddress(rm);
        scPush.visible = vis.VisibleAddress(rm);
        scPush.protoCount = 4;
        ::tour::PlacementDrawBuildPush dbPush{};
        dbPush.bins = vis.BinsAddress(rm);
        dbPush.indirect = vis.IndirectAddress(rm);
        dbPush.protoTable = table.BDA(rm);
        dbPush.protoCount = 4;
        vis.ClearFrame(rm); // zero mask + bin atomics (the frame cadence)

        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = pass2.AddEvalPass(g, 0, "PlacementEvalVis");
            PlacementEvalFrame& evalFrame = g.PassFrameData<PlacementEvalFrame>(eval);
            evalFrame.pass = &pass2;
            evalFrame.push = push;
            eval.SetRecordFn(&RecordPlacementEval);
            smvk::RenderPass& cull = ::tour::PlacementCullPrograms::AddCullPass(
                g, pass2, 0, vis, smvk::LogicalBufferHandle{}, viewSlabL);
            CullFrame& cullFrame = g.PassFrameData<CullFrame>(cull);
            cullFrame.program = &cullProgs.cullProgram;
            cullFrame.push = cullPush;
            cullFrame.groups = 4096;
            cull.SetRecordFn(&RecordCull);
            smvk::RenderPass& pre = ::tour::PlacementCullPrograms::AddPrefixPass(g, vis);
            PrefixFrame& preFrame = g.PassFrameData<PrefixFrame>(pre);
            preFrame.program = &cullProgs.prefixProgram;
            preFrame.push = cullPush;
            pre.SetRecordFn(&RecordPrefix);
            smvk::RenderPass& sc =
                ::tour::PlacementCullPrograms::AddScatterVisPass(g, pass2, 0, vis);
            ScatterVisFrame& scFrame = g.PassFrameData<ScatterVisFrame>(sc);
            scFrame.program = &cullProgs.scatterProgram;
            scFrame.push = scPush;
            scFrame.groups = 4096;
            sc.SetRecordFn(&RecordScatterVis);
            smvk::RenderPass& db = ::tour::PlacementCullPrograms::AddDrawBuildPass(g, vis);
            DrawBuildFrame& dbFrame = g.PassFrameData<DrawBuildFrame>(db);
            dbFrame.program = &cullProgs.buildProgram;
            dbFrame.push = dbPush;
            db.SetRecordFn(&RecordDrawBuild);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t n = pass2.DownloadTile(rm, 0, gpu, 4096, &overflow);
        Check(n == 1024 && overflow == 0, "gpu.vis-scatter-full");

        // ---- the CPU mirror: same instances (GPU bits), same math. ----
        // Sphere per proto + the fabricated planes + the species
        // distance — the expected visible SET per proto.
        auto sphereOf = [&](uint32_t p) {
            const ::tour::Prototype& pr = lb.prototypes.at(p);
            const glm::vec3 c = (pr.boundsMin + pr.boundsMax) * 0.5f;
            const glm::vec3 h = (pr.boundsMax - pr.boundsMin) * 0.5f;
            return glm::vec4(c, glm::length(h));
        };
        const glm::vec4 spheres[4] = {sphereOf(0), sphereOf(1), sphereOf(2), sphereOf(3)};
        const glm::vec4 mirrorPlanes[6] = {glm::vec4(1, 0, 0, 4),
                                           glm::vec4(-1, 0, 0, 36),
                                           glm::vec4(0, 1, 0, 100),
                                           glm::vec4(0, -1, 0, 100),
                                           glm::vec4(0, 0, 1, 4),
                                           glm::vec4(0, 0, -1, 36)};
        const glm::vec3 camPos(0.0f, 5.0f, 0.0f);
        std::vector<std::vector<uint32_t>> expected(4);
        unsigned faded = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const ::tour::RenderInstance& inst = gpu[i];
            const uint32_t p = inst.prototypeId;
            const float s = std::max({inst.scale.x, inst.scale.y, inst.scale.z});
            const float r = spheres[p].w * s;
            const glm::vec3 center = inst.position + glm::vec3(spheres[p]) * s;
            bool visible = true;
            // species distance (proto 1 only here)
            if (lb.prototypes.at(p).maxDrawDistance > 0.0f) {
                const float d = glm::length(center - camPos) - r;
                const float limit = lb.prototypes.at(p).maxDrawDistance;
                const float ticket = float(::tour::SplitMix32(inst.stableLow) >> 8) / 16777216.f;
                const float cutoff = fade ? limit * (.8f + .2f * ticket) : limit;
                if (d > cutoff) {
                    faded += d <= limit;
                    visible = false;
                }
            }
            if (visible)
                for (int pl = 0; pl < 6 && visible; ++pl) {
                    const glm::vec4& plane = mirrorPlanes[pl];
                    if (glm::dot(glm::vec3(plane), center) + plane.w < -r)
                        visible = false;
                }
            if (visible)
                expected[p].push_back(i);
        }

        Check(fade ? faded > 0 : faded == 0, "gpu.distance-fade-band-exercised");

        // ---- the bins readback. ----
        ::tour::PlacementBinsGpu binsOut;
        ok = rm.DownloadDataFromBuffer(vis.bins, &binsOut, sizeof(binsOut));
        Check(ok, "gpu.vis-bins-readback");
        uint32_t offset = 0;
        bool offsetsOk = true, countsOk = true;
        for (int p = 0; p < 4; ++p) {
            if (binsOut.counts[p] != expected[p].size())
                countsOk = false;
            if (binsOut.offsets[p] != offset)
                offsetsOk = false;
            offset += binsOut.counts[p];
        }
        Check(countsOk, "gpu.vis-bin-counts-parity");
        Check(offsetsOk, "gpu.vis-bin-offsets-parity");
        Check(binsOut.total == offset && binsOut.total < n, "gpu.vis-total-parity");
        Check(expected[0].size() > 0 && expected[1].size() > 0 && expected[2].size() > 0,
              "gpu.vis-all-three-bins-nonempty");
        // The weight-zero proto's bin: the ZERO-VISIBLE regression (its
        // command must still be written complete below).
        Check(expected[3].empty() && binsOut.counts[3] == 0, "gpu.vis-zero-weight-bin-empty");
        // The species distance actually culled proto 1 somewhere.
        Check(expected[1].size() < n / 3, "gpu.vis-species-distance-culls");

        // ---- the visible list: bin ranges hold exactly proto p's slots
        // (the nonzero-firstInstance VS contract). ----
        std::vector<uint32_t> visibleOut(n, 0);
        ok = rm.DownloadDataFromBuffer(vis.visible, visibleOut.data(), sizeof(uint32_t) * n);
        Check(ok, "gpu.vis-list-readback");
        bool rangesOk = true;
        for (int p = 0; p < 4; ++p) {
            std::vector<uint32_t> got(visibleOut.begin() + binsOut.offsets[p],
                                      visibleOut.begin() + binsOut.offsets[p] + binsOut.counts[p]);
            std::vector<uint32_t> want = expected[p];
            std::sort(got.begin(), got.end());
            std::sort(want.begin(), want.end());
            if (got != want) {
                rangesOk = false;
                break;
            }
        }
        Check(rangesOk, "gpu.vis-bin-range-identity");

        // ---- the indirect commands. ----
        ::tour::PlacementIndirectCmd cmds[8];
        ok = rm.DownloadDataFromBuffer(vis.indirect, cmds, ::tour::kPlacementIndirectStride * 4);
        Check(ok, "gpu.vis-indirect-readback");
        bool cmdsOk = true;
        for (int p = 0; p < 4; ++p) {
            if (cmds[p].indexCount != 300 || cmds[p].firstIndex != uint32_t(p) * 64 ||
                cmds[p].vertexOffset != 0)
                cmdsOk = false; // the push-carried table halves, WRITTEN
                                // BY THE KERNEL (compute-owned complete)
            if (cmds[p].instanceCount != binsOut.counts[p] ||
                cmds[p].firstInstance != binsOut.offsets[p])
                cmdsOk = false; // the bins-derived dynamic halves
        }
        Check(cmdsOk, "gpu.vis-indirect-commands-parity");
        // The ZERO-VISIBLE command: bin 3 draws nothing, but its command
        // is COMPLETE (the full static table + instanceCount 0) - never
        // garbage, never a stale leftover.
        Check(cmds[3].indexCount == 300 && cmds[3].firstIndex == 192 && cmds[3].vertexOffset == 0 &&
                  cmds[3].instanceCount == 0,
              "gpu.vis-zero-visible-command-complete");
        // Nonzero firstInstance occurs for later bins (the VS contract
        // walks them via SV_InstanceID).
        Check(binsOut.offsets[1] > 0 || binsOut.offsets[2] > 0, "gpu.vis-nonzero-first-instance");

        // Cull from per-slot resolved heights. The production resolver
        // is independently exercised on a stitched patch below.
        {
            auto height = [](float x, float z) { return 8.f * std::abs(x + z - 32); };
            std::vector<float> resolved(n);
            for (uint32_t i = 0; i < n; ++i)
                resolved[i] = height(gpu[i].position.x, gpu[i].position.z);
            const auto bytes = resolved.size() * sizeof(float);
            auto buf = rm.CreateBuffer(bytes, smvk::BufferType_Storage, "placement ground");
            const auto logical = rg.AddExternalBuffer(buf, "placement ground");
            const auto address = rm.GetBufferDeviceAddress(buf);
            rm.UploadDataToBuffer(buf,
                                  resolved.data(),
                                  bytes,
                                  smvk::PipelineStageBit_Compute,
                                  smvk::AccessFlags::ShaderRead);
            vis.ClearFrame(rm);
            host.RunFrame([&](smvk::RenderGraph& g) {
                auto& pass =
                    ::tour::PlacementCullPrograms::AddCullPass(g, pass2, 0, vis, {}, viewSlabL);
                smvk::BufferSyncRequest read{};
                read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                pass.AddBufferHint(logical, read);
                auto& frame = g.PassFrameData<CullFrame>(pass);
                frame.program = &cullProgs.cullProgram;
                frame.push = cullPush;
                frame.push.ground = address;
                frame.push.cullFlags = ::tour::kPlacementCullFrustum;
                frame.groups = 4096;
                pass.SetRecordFn(&RecordCull);
            });
            std::vector<uint32_t> mask((n + 31) / 32);
            Check(rm.DownloadDataFromBuffer(vis.mask, mask.data(), mask.size() * sizeof(uint32_t)),
                  "gpu.ground-readback");
            uint32_t hits = 0, edgeHits = 0, wrong = 0;
            for (uint32_t i = 0; i < n; ++i) {
                const auto& inst = gpu[i];
                auto pos = inst.position;
                pos.y = height(pos.x, pos.z);
                const auto& sphere = spheres[inst.prototypeId];
                const glm::vec3 center = pos + glm::vec3(sphere) * inst.scale.x;
                bool keep = true;
                for (const auto& plane : mirrorPlanes)
                    if (glm::dot(glm::vec3(plane), center) + plane.w < -sphere.w * inst.scale.x)
                        keep = false;
                hits += keep;
                edgeHits += keep && pos.x < 4;
                wrong += keep != bool(mask[i / 32] & (1u << (i % 32)));
            }
            Check(!wrong && hits && hits < n && edgeHits, "gpu.ground-cull-slot-parity");
            rg.FreeBuffer(logical);
        }

        // Test the production placement shader against a one-texel pyramid.
        // Project the whole tile strictly inside the view and away from the
        // near plane. Sky keeps every source, a nearer ridge rejects all.
        smvk::RenderView ortho{};
        ortho.m_viewProjectionMatrix = glm::mat4(1.0f / 256.0f);
        ortho.m_viewProjectionMatrix[3] = glm::vec4(0, 0, 0.5f, 1);
        auto camera = rm.CreateBuffer(sizeof(ortho), smvk::BufferType_Storage, "hiz test camera");
        auto depth = rm.CreateBuffer(sizeof(float), smvk::BufferType_Storage, "hiz test ridge");
        const auto cameraL = rg.AddExternalBuffer(camera, "hiz test camera");
        const auto depthL = rg.AddExternalBuffer(depth, "hiz test ridge");
        rm.UploadDataToBuffer(camera,
                              &ortho,
                              sizeof(ortho),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead);
        cullPush.renderViews = rm.GetBufferDeviceAddress(camera);
        cullPush.camPos = glm::vec3(0, 100, 0);
        cullPush.cullFlags = ::tour::kPlacementCullDiagnostic;
        cullPush.hiz = rm.GetBufferDeviceAddress(depth);
        cullPush.hizInfo = ::tour::PlacementHizInfo(1, 1, 1);
        for (float z : {0.0f, 0.95f}) {
            vis.ClearFrame(rm);
            rm.UploadDataToBuffer(depth,
                                  &z,
                                  sizeof(z),
                                  smvk::PipelineStageBit_Compute,
                                  smvk::AccessFlags::ShaderRead);
            host.RunFrame([&](smvk::RenderGraph& g) {
                auto& pass =
                    ::tour::PlacementCullPrograms::AddCullPass(g, pass2, 0, vis, {}, cameraL);
                smvk::BufferSyncRequest read{};
                read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                pass.AddBufferHint(depthL, read);
                auto& frame = g.PassFrameData<CullFrame>(pass);
                frame.program = &cullProgs.cullProgram;
                frame.push = cullPush;
                frame.groups = 4096;
                pass.SetRecordFn(&RecordCull);
            });
            ::tour::PlacementBinsGpu result{};
            Check(rm.DownloadDataFromBuffer(vis.bins, &result, sizeof(result)),
                  "gpu.vis-hiz-readback");
            uint32_t count = 0;
            for (int p = 0; p < 4; ++p)
                count += result.counts[p];
            Check(count == (z == 0 ? n : 0) && count + result.hizRejected == n,
                  z == 0 ? "gpu.vis-hiz-sky" : "gpu.vis-hiz-ridge");
        }
        rg.FreeBuffer(depthL);
        rg.FreeBuffer(cameraL);
    }

    // =====================================================================
    // 7) The PR04 ecotope mask: a PAINTED meadow graph —
    //    ecoMask(channel 0: a painted weight grid) * noise, over the
    //    heightfield (real heights + normals). The parity proves the
    //    mask's world->texel mapping + bilinear + the channel gate
    //    produce the oracle's EXACT accepted multiset on device.
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: ecotope mask\n");
    {
        // The painted mask: 2 channels over the hf extent. Channel 0 =
        // a weight island (blobby coverage); channel 1 = constant (a
        // different ecotope the program does NOT read).
        ::tour::EcotopeMaskData eco;
        eco.width = 17;
        eco.height = 17;
        eco.channels = 2;
        eco.origin = glm::vec2(100.0f, 200.0f); // the hf extent's origin
        eco.spacing = glm::vec2(1.0f, 1.0f);    // 16m over 17 texels
        eco.weights.assign(2 * 17 * 17, 0.0f);
        for (uint32_t z = 0; z < 17; ++z)
            for (uint32_t x = 0; x < 17; ++x) {
                const float dx = float(x) - 8.0f, dz = float(z) - 8.0f;
                const float d = std::sqrt(dx * dx + dz * dz);
                eco.weights[(size_t)z * 17 + x] = std::max(0.0f, 1.0f - d / 7.0f); // ch0 island
                eco.weights[289 + (size_t)z * 17 + x] = 0.5f;                      // ch1 const
            }
        Check(eco.valid(), "gpu.eco-mask-valid");

        ::tour::HeightfieldData hf;
        hf.width = 9;
        hf.height = 9;
        hf.origin = glm::vec3(100.0f, 0.0f, 200.0f);
        hf.spacing = glm::vec2(2.0f, 2.0f);
        hf.heights.resize(81);
        for (uint32_t z = 0; z < 9; ++z)
            for (uint32_t x = 0; x < 9; ++x)
                hf.heights[z * 9 + x] =
                    3.0f * float(x) - 1.5f * float(z) +
                    2.0f * ::tour::ValueNoise2D(float(x) * 0.3f, float(z) * 0.3f, 42);
        ::tour::HeightfieldDomain hdom;
        hdom.field = &hf;
        hdom.extentMin = glm::vec2(100.0f, 200.0f);
        hdom.extentMax = glm::vec2(116.0f, 216.0f);

        // The meadow program: paintedWeight * slope * noise.
        auto lb = MakeLayer(13, 0.5f, 900);
        lb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {50.0f, 75.0f, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.09f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 3, .b = 2},
        };
        lb.program.acceptIndex = 4;
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.heightfield = &hdom;
        lb.ecotope = &eco; // THE painted layer binding
        ::tour::Prototype a;
        a.weight = 1.0f;
        ::tour::Prototype b;
        b.weight = 2.0f;
        lb.prototypes.add(a);
        lb.prototypes.add(b);
        const ::tour::TileID tile{3, 0, -3};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(lb, tile);
        Check(oracle.size() > 0 && oracle.size() < 900, "gpu.eco-oracle-shape");

        ::tour::PlacementProgramGpu prog;
        Check(prog.Upload(rm, rg, lb, 0) && prog.Valid(), "gpu.eco-program-upload");
        ::tour::PlacementProgramView view = prog.View(rm);
        ::tour::PlacementEcoMaskGpu ecoGpu;
        Check(ecoGpu.Upload(rm, rg, eco) && ecoGpu.Valid(), "gpu.eco-mask-upload");
        ::tour::PlacementEcoView ecoView = ecoGpu.View(rm);
        // The GPU view's texel mapping comes from the source mask.
        ::tour::PlacementEcoView cpuSide = ::tour::PlacementEcoMaskGpu::ViewOf(eco);
        ecoView.ox = cpuSide.ox;
        ecoView.oz = cpuSide.oz;
        ecoView.sx = cpuSide.sx;
        ecoView.sz = cpuSide.sz;
        Check(ecoView.Valid() && ecoView.channels == 2, "gpu.eco-view-valid");

        ::tour::PlacementParamsGpu paramsGpu;
        ::tour::PlacementDomainParams prm;
        ::tour::ScatterBDAs bdas{};
        bdas.heights = hfGpu.Address(rm); // reuse section 3's hf upload
        ok = FillScatterParams(lb, view, ecoView, bdas, prm);
        Check(ok && prm.ecoBDA == ecoView.bda && prm.ecoChannels == 2 && prm.ecoOX == 100.0f,
              "gpu.eco-params-filled");
        ok = paramsGpu.Upload(rm, rg, prm);
        Check(ok, "gpu.eco-params-uploaded");

        pass.ClearTile(rm, 2);
        ::tour::PlacementScatterPush push;
        BuildScatterPush(lb,
                         tile,
                         pass.TileInstancesAddress(rm, 2),
                         pass.TileCountAddress(rm, 2),
                         paramsGpu.Address(rm),
                         push);
        host.RunFrame([&](smvk::RenderGraph& g) {
            smvk::RenderPass& eval = ::tour::PlacementScatterPrograms::AddScatterPass(
                g, pass, 2, {hfGpu.heightsL}, paramsGpu.logical, "PlacementScatterEco");
            ScatterEvalFrame& frame = g.PassFrameData<ScatterEvalFrame>(eval);
            frame.program = &scatter.hfProgram;
            frame.push = push;
            eval.SetRecordFn(&RecordScatterEval);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        std::vector<::tour::RenderInstance> gpu;
        uint32_t overflow = 1;
        const uint32_t n = pass.DownloadTile(rm, 2, gpu, 4096, &overflow);
        Check(overflow == 0, "gpu.eco-no-overflow");
        Check(n == oracle.size(), "gpu.eco-count-parity");
        Check(SortedEqual(gpu, oracle), "gpu.eco-multiset-parity");

        // The eco GATE on device-adjacent plumbing: a maskless layer
        // using EcotopeMask refuses the fill (never a silent zero).
        auto maskless = lb;
        maskless.ecotope = nullptr;
        ::tour::PlacementDomainParams refused;
        Check(!FillScatterParams(maskless, view, ecoView, bdas, refused),
              "gpu.eco-maskless-refuses");
        Check(!::tour::PlacementProgramGpu().Upload(rm, rg, maskless, 0),
              "gpu.eco-maskless-program-refuses");

        // One mask, one prototype. Compare the four independent dispatch
        // modes against the same snapshot. No capacity truncation permitted.
        // Non-power-of-two terrain pitches expose approximate division on
        // real island heights. Reuse the uploaded samples with new mapping.
        hf.spacing = glm::vec2(2.44140625f, 2.125f);
        eco.spacing = glm::vec2(1.220703125f, 1.125f);
        ecoView.sx = eco.spacing.x;
        ecoView.sz = eco.spacing.y;
        auto pilot = lb;
        pilot.prototypes.clear();
        pilot.prototypes.add(a);
        pilot.program.instrs.resize(1);
        pilot.program.acceptIndex = 0;
        auto replay =
            tour::PlacementReplay::Capture(pilot, tile, PlacementReplay::Rotation::FieldShader);
        tour::PlacementProgramGpu pilotProgram;
        tour::PlacementParamsGpu pilotParams;
        tour::PlacementDomainParams pilotData{};
        const bool ready =
            replay && scatter.EnsureFields(rm) && pilotProgram.Upload(rm, rg, pilot, 1) &&
            FillScatterParams(pilot, pilotProgram.View(rm), ecoView, bdas, pilotData) &&
            pilotParams.Upload(rm, rg, pilotData);
        Check(ready, "gpu.mask-pilot-ready");
        if (ready) {
            using Mode = tour::PlacementFieldMode;
            const auto cpu = replay->Run();
            Check(!cpu.instances.empty() &&
                      cpu.bytes == replay->Run(tour::PlacementReplay::Backend::Scheduled).bytes,
                  "gpu.mask-pilot-cpu-exact");
            Check(!pilotProgram.HeightfieldFlags(Mode::Combined, pilot, true, 4096) &&
                      !pilotProgram.HeightfieldFlags(Mode::Combined, pilot, false, 1) &&
                      !pilotProgram.HeightfieldFlags(Mode::Combined, pilot, false, 4096, {0, 0, 0}),
                  "gpu.mask-pilot-fallback");
            std::vector<uint8_t> baseline;
            const auto dispatch = [&](uint32_t flags, std::vector<tour::RenderInstance>& rows) {
                tour::PlacementScatterPush arm{};
                BuildScatterPush(pilot,
                                 tile,
                                 pass.TileInstancesAddress(rm, 2),
                                 pass.TileCountAddress(rm, 2),
                                 pilotParams.Address(rm),
                                 arm);
                arm.flags |= flags;
                pass.ClearTile(rm, 2);
                host.RunFrame([&](smvk::RenderGraph& g) {
                    auto& eval = tour::PlacementScatterPrograms::AddScatterPass(
                        g,
                        pass,
                        2,
                        {hfGpu.heightsL, ecoGpu.weightsL, pilotProgram.instrsL},
                        pilotParams.logical,
                        "PlacementMaskPilot");
                    auto& frame = g.PassFrameData<ScatterEvalFrame>(eval);
                    frame.program = &scatter.fieldsProgram;
                    frame.push = arm;
                    eval.SetRecordFn(&RecordScatterEval);
                });
                rm.FlushUploads();
                rm.WaitForUploads();
                uint32_t lost = 1;
                const auto count = pass.DownloadTile(rm, 2, rows, 4096, &lost);
                Check(count != UINT32_MAX && !lost, "gpu.mask-pilot-readback");
                return lost;
            };
            const auto runArm = [&](Mode mode, uint32_t expectedFlags) {
                const auto flags = pilotProgram.HeightfieldFlags(mode, pilot, false, 4096);
                Check(flags == expectedFlags, "gpu.mask-pilot-dispatch-flags");
                std::vector<tour::RenderInstance> rows;
                const auto lost = dispatch(flags, rows);
                const auto bytes = replay->EncodeReadback(rows.data(), rows.size(), lost);
                Check(bytes && SortedEqual(rows, cpu.instances), "gpu.mask-pilot-parity");
                if (!bytes)
                    return;
                if (mode == Mode::Baseline)
                    baseline = *bytes;
                Check(*bytes == baseline, "gpu.mask-pilot-exact-vs-baseline");
                if (strictReplay) {
                    if (*bytes != cpu.bytes) {
                        auto mismatch = std::mismatch(
                            bytes->begin(), bytes->end(), cpu.bytes.begin(), cpu.bytes.end());
                        std::fprintf(stderr,
                                     "mask arm %u first divergent byte %zu\n",
                                     expectedFlags,
                                     size_t(mismatch.first - bytes->begin()));
                    }
                    Check(*bytes == cpu.bytes, "gpu.mask-pilot-exact-vs-cpu");
                }
            };
            runArm(Mode::Baseline, 0u);
            runArm(Mode::Schedule, 96u);
            runArm(Mode::DirectMask, 128u);
            runArm(Mode::Combined, 224u);

            // Negative controls for stale shaders. Deliberately bypass admission
            // on known inputs. Each bit must produce a specific DIFFERENT
            // readback. An old kernel ignoring the flags cannot pass.
            auto probe = [&](FieldOp op, uint32_t bit, size_t expected) {
                pilot.program.instrs[0] = {op};
                if (!pilotProgram.Upload(rm, rg, pilot, 2) ||
                    !FillScatterParams(pilot, pilotProgram.View(rm), ecoView, bdas, pilotData) ||
                    !pilotParams.Upload(rm, rg, pilotData))
                    return false;
                if (pilotProgram.HeightfieldFlags(Mode::Combined, pilot, false, 4096) & bit)
                    return false;
                std::vector<RenderInstance> rows;
                if (dispatch(0, rows) || rows.size() == expected)
                    return false;
                return !dispatch(bit, rows) && rows.size() == expected;
            };
            Check(probe(FieldOp::PosY, 32u, 0), "gpu.mask-probe-deferred-height");
            Check(probe(FieldOp::NormalY, 64u, pilot.config.candidatesPerTile),
                  "gpu.mask-probe-deferred-normal");
            Check(probe(FieldOp::Const, 128u, cpu.instances.size()), "gpu.mask-probe-direct");
        }
        pilotParams.Destroy(rg);
        pilotProgram.Destroy(rg);
    }

    // =====================================================================
    // 8) The WORLD RUNTIME (PR05b): the FULL stack on device — the fake
    //    world (heights + paint) -> PlacementWorldRuntime::BeginFrame
    //    (the residency tick -> the harvest -> the uploads -> the scatter
    //    dispatch) -> RecordCullChain (the PR03 bins + indirect) — the
    //    exact object the renderer embeds, driven end to end.
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: world runtime\n");
    {
        using namespace smvk::terrain;
        // The fake world (a 16m terrain, the LOCKED pack constants).
        TerrainHField field;
        field.meta.worldSize = 16.0f;
        field.meta.originX = -8.0f;
        field.meta.originZ = -8.0f;
        field.meta.hTileSize = 4.0f;
        field.meta.hRes = 4;
        field.meta.gBlock = 8.0f;
        field.meta.baseY = kTerrainBaseY;
        field.meta.range = kTerrainRange;
        const uint32_t nH = field.tilesPerAxis();
        field.tiles.assign(size_t(nH) * nH,
                           std::vector<uint8_t>(size_t(field.meta.hRes) * field.meta.hRes * 4, 0));
        for (uint32_t tz = 0; tz < nH; ++tz)
            for (uint32_t tx = 0; tx < nH; ++tx) {
                auto& tile = field.tiles[size_t(tz) * nH + tx];
                for (uint32_t py = 0; py < field.meta.hRes; ++py)
                    for (uint32_t pxx = 0; pxx < field.meta.hRes; ++pxx) {
                        const float h01 = (float)(tx * 4 + pxx + tz * 4 + py) / 1024.0f;
                        uint8_t r, g;
                        EncodeRG16(h01, r, g);
                        const size_t o = (size_t(py) * field.meta.hRes + pxx) * 4;
                        tile[o] = r;
                        tile[o + 1] = g;
                    }
            }
        std::vector<std::vector<uint8_t>> sTiles(2 * 2);
        const uint32_t sRes = 8;
        for (auto& t : sTiles)
            t.assign(size_t(sRes) * sRes * 4, 0);
        for (uint32_t tz = 0; tz < 2; ++tz)
            for (uint32_t tx = 0; tx < 2; ++tx) {
                auto& tile = sTiles[size_t(tz) * 2 + tx];
                for (uint32_t py = 0; py < sRes; ++py)
                    for (uint32_t pxx = 0; pxx < sRes; ++pxx) {
                        const size_t o = (size_t(py) * sRes + pxx) * 4;
                        tile[o + 0] = uint8_t((pxx * 24 + py * 8) % 256);
                        tile[o + 3] = 255;
                    }
            }
        ::tour::WorldMaskGrid maskGrid{&sTiles, 2, sRes};

        // The meadow layer (kept alive; the runtime borrows it).
        ::tour::PlacementSystem::LayerBinding lb;
        lb.programId = 303;
        lb.program.graphSeed = 4242;
        lb.program.nodeId = 1;
        lb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {20.0f, 60.0f, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        };
        lb.program.acceptIndex = 2;
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.config.candidatesPerTile = 512;
        ::tour::Prototype pa;
        pa.weight = 1.0f;
        pa.boundsMin = glm::vec3(-0.5f, 0.0f, -0.5f);
        pa.boundsMax = glm::vec3(0.5f, 1.0f, 0.5f);
        ::tour::Prototype pb;
        pb.weight = 1.0f;
        pb.boundsMin = glm::vec3(-1.0f, 0.0f, -1.0f);
        pb.boundsMax = glm::vec3(1.0f, 3.0f, 1.0f);
        pb.maxDrawDistance = 33.0f; // the species distance: the tile sits
                                    // ~30-35m from the cam — the far part
                                    // culls, the near keeps (PARTIAL)
        lb.prototypes.add(pa);
        lb.prototypes.add(pb);

        // The CPU oracle over the SAME tile (the runtime's harvest is
        // deterministic — same inputs, same world->texel contract).
        ::tour::WorldTileData oracleData;
        Check(::tour::BuildWorldTileDomain(field, maskGrid, 8.0f, 0, 0, 2.0f, oracleData),
              "gpu.rt-oracle-domain");
        ::tour::PlacementSystem::LayerBinding oracleLayer = lb;
        ::tour::HeightfieldDomain oracleDom = oracleData.domain;
        oracleDom.field = &oracleData.heights;
        oracleLayer.heightfield = &oracleDom;
        oracleLayer.ecotope = &oracleData.eco;
        const ::tour::TileID tile{0, 0, 0};
        std::vector<::tour::RenderInstance> oracle = ::tour::EvaluateTile(oracleLayer, tile);
        Check(oracle.size() > 0 && oracle.size() < 512, "gpu.rt-oracle-shape");

        // The runtime (heap: it owns pools + maps).
        auto rt = std::make_unique<::tour::PlacementWorldRuntime>();
        rt->layer = &lb;
        rt->hfield = &field;
        rt->masks = &maskGrid;
        rt->tileSize = 8.0f;
        rt->haloMeters = 2.0f;
        rt->slotBudget = 2;
        rt->viewBudget = 1;
        rt->fieldMode = PlacementFieldMode::Combined;
        Check(rt->Create(rm, rg), "gpu.rt-create");
        Check(!rt->scatter.fieldsModule.empty() &&
                  rt->program.HeightfieldFlags(rt->fieldMode, lb, false, 4096) == 32u,
              "gpu.rt-only-height-deferred");
        Check(rt->Valid(), "gpu.rt-valid");

        // Seed the prototype table ONCE before the first chain record: the
        // cull + draw-build both read its BDA (bounds/distance for cull, index
        // ranges for draw-build) — the seed-once-at-init contract.
        {
            ::tour::PlacementIndirectCmd seeds[2] = {};
            seeds[0].indexCount = 300;
            seeds[0].firstIndex = 0;
            seeds[1].indexCount = 300;
            seeds[1].firstIndex = 64;
            Check(rt->SeedIndirect(rm, rg, 0, seeds, 2), "gpu.rt-seed-at-init");
        }

        ::tour::DependencyVersions deps;
        const glm::vec4 interest[1] = {glm::vec4(0.0f, 0.0f, 8.0f, 8.0f)};
        // Frame 1: BeginFrame (the scatter) + the cull chain — same frame,
        // the graph orders them through the external-buffer edges.
        host.RunFrame([&](smvk::RenderGraph& g) {
            rt->BeginFrame(rm, g, interest, 1, deps);
            rt->RecordCullChain(rm,
                                g,
                                0,
                                viewSlabL,
                                rm.GetBufferDeviceAddress(viewSlab),
                                0,
                                glm::vec3(0.0f, 5.0f, 0.0f),
                                ::tour::kPlacementCullFrustum | ::tour::kPlacementCullDistance);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        // The scatter parity: the slot's instances == the oracle (the
        // harvested-window contract end to end).
        int32_t foundSlot = -1;
        for (size_t s = 0; s < rt->active.size(); ++s)
            if (rt->active[s].published) {
                foundSlot = int32_t(s);
                break;
            }
        Check(foundSlot >= 0, "gpu.rt-tile-published");
        if (foundSlot >= 0) {
            std::vector<::tour::RenderInstance> gpu;
            uint32_t overflow = 1;
            const uint32_t n = rt->pass.DownloadTile(rm, uint32_t(foundSlot), gpu, 4096, &overflow);
            Check(overflow == 0 && n == oracle.size(), "gpu.rt-scatter-count-parity");
            Check(SortedEqual(gpu, oracle), "gpu.rt-scatter-multiset-parity");
            Check(rt->VisSet(foundSlot) != nullptr, "gpu.rt-visset-exposed");
            // The cull chain's bins: proto 0 all-visible-ish; proto 1 the
            // 9m species distance trims the far half (cam at the corner).
            const ::tour::PlacementVisibleSet* vs = rt->VisSet(foundSlot);
            ::tour::PlacementBinsGpu binsOut;
            ok = rm.DownloadDataFromBuffer(vs->bins, &binsOut, sizeof(binsOut));
            Check(ok, "gpu.rt-bins-readback");
            Check(binsOut.counts[0] + binsOut.counts[1] == binsOut.total && binsOut.total > 0 &&
                      binsOut.total < n,
                  "gpu.rt-total-visible-regime");
            ::tour::PlacementIndirectCmd cmds[2];
            ok =
                rm.DownloadDataFromBuffer(vs->indirect, cmds, ::tour::kPlacementIndirectStride * 2);
            Check(ok, "gpu.rt-indirect-readback");
            Check(cmds[0].instanceCount == binsOut.counts[0] && cmds[0].firstInstance == 0 &&
                      cmds[1].instanceCount == binsOut.counts[1] &&
                      cmds[1].firstInstance == binsOut.offsets[1],
                  "gpu.rt-indirect-parity");
        }

        // A second frame with the SAME interest: no re-dispatch (the
        // idle-camera rule — nothing regenerates).
        size_t dispatchesBefore = 0;
        for (const auto& a : rt->active)
            if (a.published)
                ++dispatchesBefore;
        host.RunFrame([&](smvk::RenderGraph& g) {
            rt->BeginFrame(rm, g, interest, 1, deps);
            rt->RecordCullChain(rm,
                                g,
                                0,
                                viewSlabL,
                                rm.GetBufferDeviceAddress(viewSlab),
                                0,
                                glm::vec3(0.0f, 5.0f, 0.0f),
                                ::tour::kPlacementCullFrustum | ::tour::kPlacementCullDistance);
        });
        rm.FlushUploads();
        rm.WaitForUploads();
        // Same published set; the count buffer UNTOUCHED this frame (no
        // ClearTile): the parity survives (the stable-resident contract).
        if (foundSlot >= 0) {
            std::vector<::tour::RenderInstance> gpu2;
            uint32_t overflow2 = 1;
            const uint32_t n2 =
                rt->pass.DownloadTile(rm, uint32_t(foundSlot), gpu2, 4096, &overflow2);
            Check(n2 == oracle.size() && overflow2 == 0, "gpu.rt-idle-frame-stable");
        }

        // Distinct tenants either side of world X=0. A small edit on the
        // east side must leave the western tile and program revision alone.
        if (foundSlot >= 0) {
            const glm::vec4 pair[] = {{-8.f, 0.f, 8.f, 8.f}};
            const auto update = [&] {
                host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, pair, 1, deps); });
                rm.FlushUploads();
                rm.WaitForUploads();
            };
            update();
            const auto generation = [&](int x) {
                const auto* t = rt->system.findTile(lb.programId, {x, 0, 0});
                return t ? t->generation : uint64_t{};
            };
            const auto oldWest = generation(-1), oldEast = generation(0);
            const auto revision = rt->programRevision;
            rt->InvalidateSourceWindow({5.f, 4.f}, {6.f, 5.f}, 1.f);
            update();
            Check(oldWest && oldEast && generation(-1) == oldWest && generation(0) > oldEast &&
                      rt->programRevision == revision,
                  "gpu.local-edit-reuses-neighbour-program");
            const auto east = generation(0);
            rt->InvalidateSourceWindow({1.f, 4.f}, {2.f, 5.f}, 1.f);
            update();
            Check(generation(-1) > oldWest && generation(0) > east,
                  "gpu.shared-halo-invalidates-both");
            const auto before = sTiles[3];
            for (size_t i = 0; i < before.size(); i += 4)
                sTiles[3][i] = 0;
            const uint32_t mask[]{3};
            rt->InvalidateMaskTiles(mask);
            update();
            std::vector<RenderInstance> rows;
            uint32_t overflow = 1;
            const auto count =
                rt->pass.DownloadTile(rm, uint32_t(foundSlot), rows, 4096, &overflow);
            Check(!overflow && count < oracle.size(), "gpu.local-mask-changes-resident-scatter");
            sTiles[3] = before;
            rt->InvalidateMaskTiles(mask);
            update();
            Check(rt->pass.DownloadTile(rm, uint32_t(foundSlot), rows, 4096, &overflow) ==
                          oracle.size() &&
                      !overflow && rt->programRevision == revision,
                  "gpu.local-mask-undo-restores-count");
        }

        // A terrain-edit tick (deps bump): the tile REGENERATES through
        // the runtime (a new scatter dispatch in the same frame).
        ::tour::DependencyVersions deps2;
        deps2.terrain = 5;
        host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, interest, 1, deps2); });
        rm.FlushUploads();
        rm.WaitForUploads();
        if (foundSlot >= 0) {
            std::vector<::tour::RenderInstance> gpu3;
            uint32_t overflow3 = 1;
            const uint32_t n3 =
                rt->pass.DownloadTile(rm, uint32_t(foundSlot), gpu3, 4096, &overflow3);
            Check(n3 == oracle.size() && overflow3 == 0, "gpu.rt-edit-regenerates-parity");
        }
        if (foundSlot >= 0) {
            const auto generation = rt->active[foundSlot].generation;
            const auto oldCount = lb.config.candidatesPerTile;
            lb.config.candidatesPerTile = rt->maxInstancesPerTile + 1;
            rt->BeginFrame(rm, rg, interest, 1, deps2);
            Check(rt->capacityRefused && rt->active[foundSlot].published &&
                      rt->active[foundSlot].generation == generation,
                  "gpu.rt-oversize-edit-retains-tenant");
            lb.config.candidatesPerTile = oldCount;

            // Recompile on an edit without a dependency bump. Single mask
            // with two prototypes takes scheduling only, including late slope.
            lb.program.instrs.resize(1);
            lb.program.acceptIndex = 0;
            lb.config.slopeToRock = true;
            host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, interest, 1, deps2); });
            rm.FlushUploads();
            rm.WaitForUploads();
            std::vector<RenderInstance> rows;
            uint32_t lost = 1;
            rt->pass.DownloadTile(rm, uint32_t(foundSlot), rows, 4096, &lost);
            oracleLayer.program = lb.program;
            oracleLayer.config = lb.config;
            auto edited =
                PlacementReplay::Capture(oracleLayer, tile, PlacementReplay::Rotation::FieldShader);
            Check(!rt->capacityRefused && rt->active[foundSlot].generation != generation &&
                      rt->program.HeightfieldFlags(rt->fieldMode, lb, false, 4096) == 96u &&
                      edited &&
                      edited->EncodeReadback(rows.data(), rows.size(), lost) == edited->Run().bytes,
                  "gpu.rt-replanned-slope-exact");
            lb.config.slopeToRock = false;
        }
        // The gameplay query regenerates only the nearby cells. Compare
        // its centers and radii against a real GPU scatter after a repaint.
        using Forest = tour::CanopyConfig;
        for (auto& pixels : sTiles)
            for (size_t i = 1; i < pixels.size(); i += 4)
                pixels[i] = uint8_t((i * 13 + 19) % 256);
        lb.program.graphSeed = Forest::Seed;
        lb.program.nodeId = Forest::Node;
        rt->maskChannel = 1;
        Check(rt->HarvestChannels() == 1 && rt->ProgramRevisionHash(lb, deps2, 1, 0) !=
                                                rt->ProgramRevisionHash(lb, deps2, 1, 1),
              "gpu.rt-harvest-channel-identity");
        lb.program.instrs = {{.op = tour::FieldOp::EcotopeMask, .params = {0.f}}};
        lb.program.acceptIndex = 0;
        lb.config.candidatesPerTile = Forest::Side * Forest::Side;
        lb.config.minScale = Forest::MinScale;
        lb.config.maxScale = Forest::MaxScale;
        rt->canopy = true;
        rt->stampCrowns = true;
        rt->crownTops[0] = 10.f;
        rt->crownTops[1] = 5.f;
        rt->viewBudget = 2;
        Check(rt->Create(rm, rg) && !rt->crownLogical.empty(), "gpu.canopy-fog-buffer");
        Check(!rt->scatter.fieldsModule.empty() && rt->scatter.fieldsCanopy,
              "gpu.canopy-loads-specialized-module");
        // Resolve two different terrain selections from the same resident
        // instances. Poison odd west-edge vertices that collapse at the seam.
        TestGround surface{};
        surface.blockSize = surface.region.z = 8.f;
        surface.invSize = 1.f / surface.blockSize;
        const auto crease = [](float x, float z) { return 8.f * std::abs(x + z - 4.f); };
        auto patch = rm.CreateBuffer(sizeof(surface), smvk::BufferType_Storage, "root selection");
        const auto patchL = rg.AddExternalBuffer(patch, "root selection");
        const auto base = rm.GetBufferDeviceAddress(patch);
        surface.patches = base + offsetof(TestGround, region);
        surface.samples = base + offsetof(TestGround, data);
        ++deps2.terrain;
        for (uint32_t f = 0; f < 2; ++f) {
            for (int z = 0; z <= 16; ++z)
                for (int x = 0; x <= 16; ++x)
                    surface.data[z * 17 + x].x =
                        !x && (z & 1) ? 1000.f : crease(.5f * x, .5f * z) + 32.f * f;
            rm.UploadDataToBuffer(patch,
                                  &surface,
                                  sizeof(surface),
                                  smvk::PipelineStageBit_Compute,
                                  smvk::AccessFlags::ShaderRead);
            host.RunFrame([&](smvk::RenderGraph& g) {
                rt->BeginFrame(rm, g, interest, 1, deps2);
                rt->ResolveRoots(rm,
                                 g,
                                 f,
                                 patchL,
                                 base,
                                 base + offsetof(TestGround, trackOrigin),
                                 {4.f, 4.f},
                                 -100.f,
                                 0);
            });
            rm.FlushUploads();
            rm.WaitForUploads();
        }
        for (uint32_t f = 0; f < 2; ++f) {
            const auto& binding = rt->ground[f];
            const unsigned side = rt->ContactSide;
            std::vector<float> grid(rt->ContactBytes / sizeof(float), -1.f);
            bool match =
                binding.contacts &&
                binding.contacts == binding.address + sizeof(float) * rt->slotBudget *
                                                          rt->pass.desc.maxInstancesPerTile &&
                rm.DownloadDataFromBuffer(binding.heights,
                                          grid.data(),
                                          grid.size() * sizeof(float),
                                          binding.contacts - binding.address);
            match &= grid[2] == surface.blockSize / 2048.f && grid[2] * grid[3] == 1.f;
            for (unsigned z = 0; match && z < side; ++z)
                for (unsigned x = 0; x < side; ++x) {
                    const float h = crease(grid[0] + x * grid[2], grid[1] + z * grid[2]) + 32.f * f;
                    match &= std::abs(grid[4 + z * side + x] - h) < 1.e-4f;
                }
            Check(match, "gpu.ground-contact-grid-per-flight");
            Check(std::all_of(grid.begin() + 4 + side * side,
                              grid.end(),
                              [](float cover) { return cover == 0.f; }),
                  "gpu.ground-contact-no-snow-clears-cover");
        }
        rg.FreeBuffer(patchL);
        bool compared = false;
        for (auto& tile : rt->active) {
            if (!tile.published)
                continue;
            std::vector<tour::TreeCylinder> trees;
            const tour::TrunkShape shapes[] = {{.3f, 10.f}, {.15f, 5.f}};
            // Compare the GPU's single uploaded plane to the original
            // four-channel CPU world, independent of the remap.
            tour::WorldTileData source;
            Check(tile.data.eco.channels == 1 && tour::BuildWorldTileDomain(field,
                                                                            maskGrid,
                                                                            rt->tileSize,
                                                                            tile.key.tile.x,
                                                                            tile.key.tile.z,
                                                                            rt->haloMeters,
                                                                            source),
                  "gpu.canopy-density-plane");
            tour::QueryCanopy(source, tile.key.tile, shapes, {0, 0}, {4, 8}, trees);
            tour::QueryCanopy(source, tile.key.tile, shapes, {4, 0}, {8, 8}, trees);
            std::vector<tour::RenderInstance> gpu;
            uint32_t overflow = 1;
            rt->pass.DownloadTile(rm, tile.slot, gpu, lb.config.candidatesPerTile, &overflow);
            for (uint32_t f = 0; f < 2; ++f) {
                std::vector<float> roots(gpu.size());
                const auto offset = sizeof(float) * tile.slot * rt->pass.desc.maxInstancesPerTile;
                bool match =
                    rt->RootAddress(f, tile.slot) != 0 &&
                    rm.DownloadDataFromBuffer(
                        rt->ground[f].heights, roots.data(), roots.size() * sizeof(float), offset);
                unsigned edge = 0;
                for (size_t i = 0; match && i < gpu.size(); ++i) {
                    const auto p = gpu[i].position;
                    edge += p.x < .5f;
                    match &= std::abs(roots[i] - (crease(p.x, p.z) + 32.f * f)) < 1.e-4f;
                }
                Check(match && edge > 0, "gpu.ground-stitched-triangle-parity");
            }
            rt->ResolveRoots(rm, rg, 0, {}, 0);
            Check(!rt->ground[0].contacts && rt->ground[1].contacts &&
                      !rt->RootAddress(0, tile.slot) && rt->RootAddress(1, tile.slot),
                  "gpu.ground-clear-one-flight");
            std::sort(gpu.begin(), gpu.end(), [](const auto& a, const auto& b) {
                return a.stableLow < b.stableLow;
            });
            std::sort(trees.begin(), trees.end(), [](const auto& a, const auto& b) {
                return a.id.w[0] < b.id.w[0];
            });
            compared = !overflow && gpu.size() == trees.size() && trees.size() > 100;
            for (size_t i = 0; compared && i < trees.size(); ++i) {
                const auto& tree = trees[i];
                const auto root = gpu[i].position - glm::vec3(0, .45f * gpu[i].scale.x, 0);
                compared =
                    tree.id.w[0] == gpu[i].stableLow && tree.species == gpu[i].prototypeId &&
                    glm::length(tree.root - root) < 1.e-4f &&
                    std::abs(tree.scale - gpu[i].scale.x) < 1.e-5f &&
                    std::abs(tree.radius - shapes[tree.species].radius * gpu[i].scale.x) < 1.e-5f;
            }
            // Read the actual companion height field, including rejected
            // cells. Its addresses must stay independent of append order.
            std::vector<float> heights(Forest::Side * Forest::Side);
            const auto bytes = heights.size() * sizeof(float);
            bool stamps = rm.DownloadDataFromBuffer(
                rt->crownBuffer, heights.data(), bytes, size_t(tile.slot) * bytes);
            // Recover each candidate by identity. Jittered XZ can round
            // onto the next grid line, so floor(root / pitch) is ambiguous.
            size_t occupied = 0;
            for (uint32_t j = 0; stamps && j < heights.size(); ++j) {
                if (heights[j] < -1.e19f)
                    continue;
                ++occupied;
                const auto id = tour::MakeStableID(Forest::Seed, Forest::Node, tile.key.tile, 0, j);
                auto it = std::lower_bound(
                    trees.begin(), trees.end(), id.w[0], [](const auto& tree, uint32_t lo) {
                        return tree.id.w[0] < lo;
                    });
                while (it != trees.end() && it->id.w[0] == id.w[0] && it->id != id)
                    ++it;
                stamps = it != trees.end() && it->id == id &&
                         std::abs(heights[j] - (it->root.y + it->height)) < 1.e-4f;
                if (!stamps)
                    std::printf("Crown %u: height %.7f expected %.7f\n",
                                j,
                                heights[j],
                                it != trees.end() && it->id == id ? it->root.y + it->height : -1.f);
            }
            if (occupied != trees.size())
                std::printf("Crown heights %zu CPU %zu\n", occupied, trees.size());
            stamps &= occupied == trees.size();
            Check(stamps, "gpu.canopy-fog-height-parity");
            std::printf("Canopy parity GPU %zu CPU %zu\n", gpu.size(), trees.size());
            break;
        }
        Check(compared, "gpu.canopy-cpu-trunk-parity");
        Check(rt->fieldDispatches && !rt->fieldFallbacks && rt->fieldFlagsSeen == 224u,
              "gpu.canopy-specialized-dispatch");
        auto resolved = lb;
        resolved.ecotope = &rt->active.front().data.eco;
        auto eligible = [&](PlacementFieldMode mode) {
            return rt->program.HeightfieldFlags(mode, resolved, true, Forest::Side * Forest::Side);
        };
        Check(eligible(PlacementFieldMode::Combined) == 224u &&
                  !eligible(PlacementFieldMode::Baseline) &&
                  !eligible(PlacementFieldMode::Schedule) &&
                  !eligible(PlacementFieldMode::DirectMask),
              "gpu.canopy-mode-gate");
        resolved.config.minSpacing = 1.f;
        Check(!eligible(PlacementFieldMode::Combined), "gpu.canopy-no-constraints");
        resolved.config.minSpacing = 0.f;
        resolved.ecotope = &oracleData.eco;
        Check(!eligible(PlacementFieldMode::Combined), "gpu.canopy-refuse-unmapped-mask");
        resolved.ecotope = &rt->active.front().data.eco;
        --resolved.config.candidatesPerTile;
        Check(!eligible(PlacementFieldMode::Combined), "gpu.canopy-wrong-lattice");
        // Paint two exclusive species and an overlapping interior band.
        // Compare the actual single-plane GPU upload against the four-plane
        // collision query. Tile (0,0) is terrain block (1,1) in this world.
        using Collections = tour::worldchannels::EcotopeCollections;
        auto mix = std::make_shared<Collections>();
        mix->tiles.resize(4);
        auto& stands = mix->tiles[3].stands;
        for (unsigned j = 0; j < Collections::StandSide; ++j)
            for (unsigned i = 0; i < Collections::StandSide; ++i)
                stands.push_back(i < 8 ? 7u : i >= 24 ? 0xff000038u : 0x8000000eu);
        maskGrid.canopySource = mix;
        ++deps2.terrain;
        host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, interest, 1, deps2); });
        rm.FlushUploads();
        rm.WaitForUploads();
        bool mixCompared = false;
        for (const auto& tile : rt->active) {
            if (!tile.published)
                continue;
            tour::WorldTileData source;
            Check(tour::BuildWorldTileDomain(field, maskGrid, 8.f, 0, 0, rt->haloMeters, source) &&
                      source.stands == stands,
                  "gpu.canopy-stand-harvest");
            std::vector<tour::TreeCylinder> trees;
            const tour::TrunkShape shapes[] = {{.3f, 10.f}, {.15f, 5.f}};
            tour::QueryCanopy(source, tile.key.tile, shapes, {0, 0}, {8, 8}, trees);
            std::vector<tour::RenderInstance> gpu;
            uint32_t overflow = 1;
            rt->pass.DownloadTile(rm, tile.slot, gpu, lb.config.candidatesPerTile, &overflow);
            std::sort(gpu.begin(), gpu.end(), [](const auto& a, const auto& b) {
                return a.stableLow < b.stableLow;
            });
            std::sort(trees.begin(), trees.end(), [](const auto& a, const auto& b) {
                return a.id.w[0] < b.id.w[0];
            });
            mixCompared = !overflow && gpu.size() == trees.size() && !gpu.empty();
            unsigned left = 0, right = 0, middle[2]{};
            for (size_t i = 0; mixCompared && i < trees.size(); ++i) {
                const auto& t = trees[i];
                const auto& r = gpu[i];
                mixCompared = t.id.w[0] == r.stableLow && t.species == r.prototypeId &&
                              r.prototypeId < 2 && std::abs(t.scale - r.scale.x) < 1.e-5f;
                if (r.position.x < 1.99f) {
                    ++left;
                    mixCompared &=
                        r.prototypeId == 0 && (r.customB & 255) < 24 && (r.customB >> 8u) == 256;
                } else if (r.position.x > 6.01f) {
                    ++right;
                    mixCompared &=
                        r.prototypeId == 1 && (r.customB & 255) > 231 && (r.customB >> 8u) == 511;
                } else if (r.position.x > 2.01f && r.position.x < 5.99f && r.prototypeId < 2) {
                    ++middle[r.prototypeId];
                    const auto tint = r.customB & 255;
                    mixCompared &= tint > 104 && tint < 152 && (r.customB >> 8u) == 384;
                }
            }
            Check(left && right && middle[1] && middle[0] > middle[1] * 4 &&
                      middle[0] < middle[1] * 8,
                  "gpu.canopy-weighted-stands");
            std::printf(
                "Canopy stands left %u centre %u/%u right %u\n", left, middle[0], middle[1], right);
            break;
        }
        Check(mixCompared, "gpu.canopy-cpu-weighted-species-tint-parity");
        // Clearing the placement mask must also erase every prior crown.
        for (auto& pixels : sTiles)
            for (size_t i = 1; i < pixels.size(); i += 4)
                pixels[i] = 0;
        ++deps2.terrain;
        host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, interest, 1, deps2); });
        rm.FlushUploads();
        rm.WaitForUploads();
        bool cleared = false;
        for (const auto& tile : rt->active) {
            if (!tile.published)
                continue;
            std::vector<float> heights(Forest::Side * Forest::Side);
            const auto bytes = heights.size() * sizeof(float);
            cleared =
                rm.DownloadDataFromBuffer(
                    rt->crownBuffer, heights.data(), bytes, size_t(tile.slot) * bytes) &&
                std::all_of(heights.begin(), heights.end(), [](float h) { return h < -1.e19f; });
            break;
        }
        Check(cleared, "gpu.canopy-fog-repaint-clears-height");
        // Inverting the empty mask must switch back to the interpreter.
        // A stale specialized dispatch would emit zero trees.
        const auto before = rt->fieldDispatches;
        lb.program.instrs.push_back({.op = FieldOp::Invert, .a = 0});
        lb.program.acceptIndex = 1;
        host.RunFrame([&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, interest, 1, deps2); });
        bool fellBack = false;
        for (const auto& tile : rt->active) {
            if (!tile.published)
                continue;
            std::vector<RenderInstance> rows;
            uint32_t lost = 1;
            const auto cells = lb.config.candidatesPerTile;
            fellBack = rt->pass.DownloadTile(rm, tile.slot, rows, cells, &lost) == cells && !lost;
            break;
        }
        Check(fellBack && rt->fieldFallbacks && rt->fieldDispatches == before,
              "gpu.canopy-edit-falls-back");
        rt->Destroy(rg);
    }

    // =====================================================================
    // 8b) The WORLD RUNTIME's REVIEW REGRESSIONS (the 2026-11 findings,
    //     the c49ad10 follow-up): the seed-at-init contract (#6 — tiles
    //     publishing LATER must receive the cached immutable halves; the
    //     old code seeded only already-published slots, so the documented
    //     seed-once-at-init pattern seeded NOTHING), the slot LRU (#4 —
    //     a published slot must be eviction-eligible; a stuck
    //     "generating" claim starved the whole budget), the min-spacing
    //     wiring (#5 + #7 — the per-tile ALIVE flags reach the cull so
    //     constraint-rejected instances never reach the draws, and TWO
    //     constrained tiles stay independent through the one-trio-per-
    //     frame pacing), and the program revision (#8 — an edited graph
    //     re-uploads before the tiles regenerate under it).
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: world runtime regressions\n");
    {
        using namespace smvk::terrain;
        // The same fake 16 m world as section 8 (2x2 world tiles @ 8 m).
        TerrainHField field;
        field.meta.worldSize = 16.0f;
        field.meta.originX = -8.0f;
        field.meta.originZ = -8.0f;
        field.meta.hTileSize = 4.0f;
        field.meta.hRes = 4;
        field.meta.gBlock = 8.0f;
        field.meta.baseY = kTerrainBaseY;
        field.meta.range = kTerrainRange;
        const uint32_t nH = field.tilesPerAxis();
        field.tiles.assign(size_t(nH) * nH,
                           std::vector<uint8_t>(size_t(field.meta.hRes) * field.meta.hRes * 4, 0));
        for (uint32_t tz = 0; tz < nH; ++tz)
            for (uint32_t tx = 0; tx < nH; ++tx) {
                auto& tile = field.tiles[size_t(tz) * nH + tx];
                for (uint32_t py = 0; py < field.meta.hRes; ++py)
                    for (uint32_t pxx = 0; pxx < field.meta.hRes; ++pxx) {
                        const float h01 = (float)(tx * 4 + pxx + tz * 4 + py) / 1024.0f;
                        uint8_t r, g;
                        EncodeRG16(h01, r, g);
                        const size_t o = (size_t(py) * field.meta.hRes + pxx) * 4;
                        tile[o] = r;
                        tile[o + 1] = g;
                    }
            }
        std::vector<std::vector<uint8_t>> sTiles(2 * 2);
        const uint32_t sRes = 8;
        for (auto& t : sTiles)
            t.assign(size_t(sRes) * sRes * 4, 0);
        for (uint32_t tz = 0; tz < 2; ++tz)
            for (uint32_t tx = 0; tx < 2; ++tx) {
                auto& tile = sTiles[size_t(tz) * 2 + tx];
                for (uint32_t py = 0; py < sRes; ++py)
                    for (uint32_t pxx = 0; pxx < sRes; ++pxx) {
                        const size_t o = (size_t(py) * sRes + pxx) * 4;
                        tile[o + 0] = uint8_t((pxx * 24 + py * 8) % 256);
                        tile[o + 3] = 255;
                    }
            }
        ::tour::WorldMaskGrid maskGrid{&sTiles, 2, sRes};

        // The layer: the meadow program + MIN-SPACING 4 (the GPU
        // constraint gate's own shape rule — dimY = 128/4+2 = 34 <= 64;
        // a tighter spacing cannot run the trio at all, exactly like the
        // Grid volumes).
        ::tour::PlacementSystem::LayerBinding lb;
        lb.programId = 313;
        lb.program.graphSeed = 9191;
        lb.program.nodeId = 1;
        lb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {20.0f, 60.0f, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        };
        lb.program.acceptIndex = 2;
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.config.candidatesPerTile = 256;
        lb.config.minSpacing = 4.0f;
        ::tour::Prototype pa;
        pa.weight = 1.0f;
        pa.boundsMin = glm::vec3(-0.5f, 0.0f, -0.5f);
        pa.boundsMax = glm::vec3(0.5f, 1.0f, 0.5f);
        ::tour::Prototype pb;
        pb.weight = 1.0f;
        pb.boundsMin = glm::vec3(-1.0f, 0.0f, -1.0f);
        pb.boundsMax = glm::vec3(1.0f, 3.0f, 1.0f);
        lb.prototypes.add(pa);
        lb.prototypes.add(pb);

        // The per-tile CPU oracle (min-spaced) + the RAW (spacing 0)
        // reference — the constraint must actually kill a measurable
        // fraction or the checks below are vacuous.
        const auto oracleFor = [&](int32_t tx,
                                   int32_t tz,
                                   float minSpacing,
                                   std::vector<::tour::RenderInstance>& out) {
            ::tour::WorldTileData data;
            if (!::tour::BuildWorldTileDomain(field, maskGrid, 8.0f, tx, tz, 2.0f, data))
                return false;
            ::tour::PlacementSystem::LayerBinding layer = lb;
            ::tour::HeightfieldDomain dom = data.domain;
            dom.field = &data.heights;
            layer.heightfield = &dom;
            layer.ecotope = &data.eco;
            layer.config.minSpacing = minSpacing;
            out = ::tour::EvaluateTile(layer, ::tour::TileID{tx, 0, tz});
            return true;
        };
        std::vector<::tour::RenderInstance> minSpaced[2], rawRef[2];
        Check(oracleFor(0, 0, 4.0f, minSpaced[0]) && !minSpaced[0].empty(),
              "gpu.rr-oracle-tileA-minspaced");
        Check(oracleFor(-1, 0, 4.0f, minSpaced[1]) && !minSpaced[1].empty(),
              "gpu.rr-oracle-tileB-minspaced");
        Check(oracleFor(0, 0, 0.0f, rawRef[0]) && rawRef[0].size() > minSpaced[0].size(),
              "gpu.rr-oracle-raw-larger (min-spacing kills a fraction)");
        Check(oracleFor(-1, 0, 0.0f, rawRef[1]) && rawRef[1].size() > minSpaced[1].size(),
              "gpu.rr-oracle-raw-larger-B");

        auto rt = std::make_unique<::tour::PlacementWorldRuntime>();
        rt->layer = &lb;
        rt->hfield = &field;
        rt->masks = &maskGrid;
        rt->tileSize = 8.0f;
        rt->haloMeters = 2.0f;
        rt->slotBudget = 2;
        rt->viewBudget = 1;
        // Create exercises the FULL constraint allocation (the review's
        // #3: EnsureShaders alone left UploadParams/Clear asserting).
        Check(rt->Create(rm, rg) && rt->Valid(), "gpu.rr-create");

        // THE SEED-AT-INIT CONTRACT (#6): seed BEFORE any tile is live —
        // the documented renderer pattern. The table is cached and every
        // publish below must carry it.
        {
            ::tour::PlacementIndirectCmd seeds[2] = {};
            seeds[0].indexCount = 300;
            seeds[0].firstIndex = 0;
            seeds[1].indexCount = 300;
            seeds[1].firstIndex = 64;
            Check(rt->SeedIndirect(rm, rg, 0, seeds, 2), "gpu.rr-seed-at-init");
        }

        // The frame driver: BeginFrame + the ALIVE-ONLY cull (no frustum, no
        // distance — the bins then count EXACTLY the alive instances), until
        // the caller's predicate holds (the constraint PACING defers the second
        // tile of a multi-activation frame to a later frame; stale out-of-
        // interest tenants can stay published on the GPU slots by design — the
        // LRU cache — so the predicates match on the CURRENT interest's keys).
        ::tour::DependencyVersions deps;
        const auto publishedCount = [&](const std::function<bool(const ::tour::TileKey&)>& match) {
            uint32_t n = 0;
            for (const auto& a : rt->active)
                if (a.published && match(a.key))
                    ++n;
            return n;
        };
        const auto runFramesUntil = [&](const glm::vec4* interest,
                                        size_t n,
                                        const std::function<bool()>& done,
                                        uint32_t cap) {
            for (uint32_t f = 0; f < cap; ++f) {
                host.RunFrame([&](smvk::RenderGraph& g) {
                    rt->BeginFrame(rm, g, interest, n, deps);
                    rt->RecordCullChain(rm,
                                        g,
                                        0,
                                        viewSlabL,
                                        rm.GetBufferDeviceAddress(viewSlab),
                                        0,
                                        glm::vec3(0.0f, 5.0f, 0.0f),
                                        ::tour::kPlacementCullAlive);
                });
                rm.FlushUploads();
                rm.WaitForUploads();
                if (done())
                    return f + 1;
            }
            return cap;
        };
        const auto zIs = [](int32_t z) {
            return [z](const ::tour::TileKey& k) { return k.tile.z == z; };
        };
        // TWO tiles in one interest (the pacing: one trio per frame —
        // both must still reach their own correct constraint state).
        const glm::vec4 interestAB[1] = {glm::vec4(-8.0f, 0.0f, 8.0f, 8.0f)};
        Check(runFramesUntil(
                  interestAB, 1, [&] { return publishedCount(zIs(0)) == 2; }, 8) < 8,
              "gpu.rr-two-tiles-published (pacing converges)");

        // Per published tile: the seed table (#6), the ALIVE parity (#5
        // — the cull drops constraint-killed instances; the bins equal
        // the min-spaced oracle, NOT the raw scatter), and the per-tile
        // flag2 readback (#7 — two constrained tiles, independent state).
        {
            uint32_t checked = 0;
            for (size_t s = 0; s < rt->active.size(); ++s) {
                const auto& at = rt->active[s];
                if (!at.published)
                    continue;
                ++checked;
                const bool isTileB = at.key.tile.x == -1;
                const std::vector<::tour::RenderInstance>& oracle =
                    isTileB ? minSpaced[1] : minSpaced[0];
                // (#6) the immutable halves arrived with the publish.
                const ::tour::PlacementVisibleSet* vs = rt->VisSet(int32_t(s));
                ::tour::PlacementIndirectCmd cmds[2] = {};
                ok = vs && rm.DownloadDataFromBuffer(
                               vs->indirect, cmds, ::tour::kPlacementIndirectStride * 2);
                Check(ok && cmds[0].indexCount == 300 && cmds[1].indexCount == 300,
                      "gpu.rr-seed-applied-at-publish (the cached table)");
                // (#5) the bins: alive-only cull == the min-spaced oracle.
                ::tour::PlacementBinsGpu bins{};
                ok = rm.DownloadDataFromBuffer(vs->bins, &bins, sizeof(bins));
                Check(ok && bins.total == oracle.size() &&
                          bins.counts[0] + bins.counts[1] == bins.total,
                      "gpu.rr-bins-equal-minspaced-oracle (the alive filter)");
                // (#7) the per-tile flag2: .y == 1 exactly the oracle size.
                std::vector<glm::uvec2> flags(2 * size_t(rt->pass.desc.maxInstancesPerTile));
                ok = rm.DownloadDataFromBuffer(at.aliveBuffer,
                                               flags.data(),
                                               sizeof(uint32_t) * 2 *
                                                   rt->pass.desc.maxInstancesPerTile);
                size_t aliveFlags = 0;
                if (ok)
                    for (const auto& f : flags)
                        if (f.y == 1u)
                            ++aliveFlags;
                Check(ok && aliveFlags == oracle.size(),
                      "gpu.rr-flag2-per-tile (two constrained tiles, independent)");
            }
            Check(checked == 2, "gpu.rr-exactly-two-published");
        }

        // THE SLOT LRU (#4): move the interest to the other two tiles.
        // A published slot was stuck "generating" pre-fix — Claim() could
        // only refuse once the budget filled and NO new tile would ever
        // activate. Post-fix the old two evict (LRU) and the new two
        // publish — with their own seeds (#6 held for later tenants).
        const glm::vec4 interestCD[1] = {glm::vec4(-8.0f, -8.0f, 8.0f, 0.0f)};
        const uint32_t cdFrames =
            runFramesUntil(interestCD, 1, [&] { return publishedCount(zIs(-1)) == 2; }, 8);
        Check(cdFrames < 8, "gpu.rr-lru-reuse (the moved interest activates)");
        {
            bool newKeysOnly = true;
            for (const auto& at : rt->active) {
                if (!at.published)
                    continue;
                if (at.key.tile.z >= 0)
                    newKeysOnly = false;
            }
            Check(publishedCount(zIs(-1)) == 2, "gpu.rr-lru-two-published");
            Check(newKeysOnly, "gpu.rr-lru-serves-the-new-interest");
            // The new tenants carry the seed table too.
            for (size_t s = 0; s < rt->active.size(); ++s) {
                if (!rt->active[s].published)
                    continue;
                const ::tour::PlacementVisibleSet* vs = rt->VisSet(int32_t(s));
                ::tour::PlacementIndirectCmd cmds[2] = {};
                ok = vs && rm.DownloadDataFromBuffer(
                               vs->indirect, cmds, ::tour::kPlacementIndirectStride * 2);
                Check(ok && cmds[0].indexCount == 300, "gpu.rr-lru-new-tenant-seeded");
                break; // one representative is enough
            }
        }

        // THE PROGRAM REVISION (#8): edit the graph (the slope mask now
        // rejects everything — 1 - smoothstep(-2,-1,~0) == 0) + bump the
        // dep version. The tiles regenerate AND the GPU program must
        // re-upload — the regenerated tile matches the UPDATED oracle
        // (pre-fix the stale SSA served the old density: a non-empty
        // tile against an empty oracle). The pacing completes one
        // regeneration per frame (the deferred one reverts to Dirty and
        // finishes on a later frame — stale content serving meanwhile,
        // the documented deferral contract), so drive frames until BOTH
        // current-interest tiles are empty.
        {
            lb.program.instrs[1] = ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask,
                                                      .params = {-2.0f, -1.0f, 0, 0}};
            ::tour::DependencyVersions deps2;
            deps2.biome = 3;
            std::vector<::tour::RenderInstance> updated[1];
            Check(oracleFor(0, -1, 4.0f, updated[0]) && updated[0].empty(),
                  "gpu.rr-updated-oracle-empty");
            bool allEmpty = false;
            for (uint32_t f = 0; f < 8 && !allEmpty; ++f) {
                host.RunFrame(
                    [&](smvk::RenderGraph& g) { rt->BeginFrame(rm, g, interestCD, 1, deps2); });
                rm.FlushUploads();
                rm.WaitForUploads();
                allEmpty = true;
                for (size_t s = 0; s < rt->active.size(); ++s) {
                    // Only the CURRENT interest's tiles (the GPU slots
                    // are an LRU cache: an out-of-interest stale tenant
                    // may stay published until reassigned — by design).
                    if (!rt->active[s].published || rt->active[s].key.tile.z != -1)
                        continue;
                    std::vector<::tour::RenderInstance> gpu;
                    uint32_t overflow = 1;
                    const uint32_t n = rt->pass.DownloadTile(rm, uint32_t(s), gpu, 256, &overflow);
                    if (n != 0 || overflow != 0)
                        allEmpty = false;
                }
            }
            Check(allEmpty, "gpu.rr-program-revision-served (the edited graph re-uploaded)");
        }
        rt->Destroy(rg);
    }

    std::fprintf(stderr, "[place-gpu] stage: sprite emission\n");
    TestSpriteEmission(host);

    // =====================================================================
    // 9) The MESH PARTICLES (PR06): the exit gate — a GPU emitter spawns
    //    SPINNING 3D mesh variants, moves them, expires them, bins them
    //    per mesh, and the chain emits the indirect commands — with no
    //    CPU per-particle work anywhere. The billboard system stays
    //    untouched (separate buffers, separate kernels).
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: mesh particles\n");
    {
        smvk::MeshParticles mp;
        smvk::MeshParticlesDesc mpd{};
        mpd.maxParticles = 4096;
        mpd.maxEmitters = 8;
        Check(mp.Ensure(rm, rg, 2, mpd) && mp.Valid(), "gpu.mp-create");
        Check(mp.ShadersValid(), "gpu.mp-shaders");

        // Two emitters, two MESH variants: rocks (mesh 0, slow spin) +
        // leaves (mesh 1, fast spin). Bounded life so the expiry + the
        // free-list recycle are observable inside a few frames.
        smvk::MeshParticleEmitterGpu rows[2];
        rows[0].position = glm::vec4(0.0f, 0.0f, 0.0f, 0.5f);
        rows[0].direction = glm::vec4(0.0f, 1.0f, 0.0f, 0.7f);
        rows[0].velocity = glm::vec4(1.0f, 3.0f, 0.0f, 1.0f);
        rows[0].life = glm::vec4(0.6f, 0.9f, 40.0f, 0.0f); // mesh 0
        rows[0].spin = glm::vec4(2.0f, 6.0f, 11.0f, 0.1f);
        rows[0].size = glm::vec4(0.4f, 0.2f, 0.25f, 0.0f);
        rows[0].color = glm::vec4(0.7f, 0.65f, 0.6f, 0.0f);
        rows[1] = rows[0];
        rows[1].position = glm::vec4(2.0f, 0.0f, 2.0f, 0.3f);
        rows[1].velocity = glm::vec4(0.5f, 2.0f, 0.0f, 0.4f);
        rows[1].life = glm::vec4(0.3f, 0.5f, 80.0f, 1.0f); // mesh 1
        rows[1].spin = glm::vec4(8.0f, 16.0f, 77.0f, 0.3f);
        rows[1].size = glm::vec4(0.25f, 0.08f, 0.3f, 0.0f);
        rows[1].color = glm::vec4(0.4f, 0.6f, 0.25f, 0.0f);
        mp.UpdateEmitters(rm, 0, rows, 2);
        // Uploading flight 1 must leave flight 0 intact. Using the source
        // offset in place of the destination used to overwrite slice zero.
        auto other = rows[1];
        other.position.x = 53.0f;
        mp.UpdateEmitters(rm, 1, &other, 1);
        smvk::MeshParticleEmitterGpu checkRow{};
        Check(rm.DownloadDataFromBuffer(mp.emittersBuffer, &checkRow, sizeof(checkRow)) &&
                  checkRow.position == rows[0].position,
              "gpu.mp-flight0-retained");
        Check(rm.DownloadDataFromBuffer(mp.emittersBuffer,
                                        &checkRow,
                                        sizeof(checkRow),
                                        mpd.maxEmitters * sizeof(checkRow)) &&
                  checkRow.position == other.position,
              "gpu.mp-flight1-updated");

        // ---- THE EMIT-ONLY frame: the spawn quaternions BEFORE any sim
        // step (the sim NORMALIZES, so a post-sim length check cannot see
        // a broken emitter — the review's finding: the retired Shoemake
        // form produced |q|^2 = 1 + s1^2*cos^2 > 1). One frame of emit
        // alone, read the pool, check every live rotation's length.
        {
            smvk::MeshParticlesEmitPush ep0;
            ep0.emitters = mp.EmittersSliceAddress(rm, 0);
            ep0.emitterState = mp.EmitterStateAddress(rm);
            ep0.particles = mp.ParticlesAddress(rm);
            ep0.freeList = mp.FreeListAddress(rm);
            ep0.emitterCount = 2;
            ep0.maxParticles = mpd.maxParticles;
            ep0.dt = 1.0f / 60.0f;
            ep0.frameSeed = 7u;
            host.RunFrame([&](smvk::RenderGraph& g) {
                smvk::RenderPass& emit = mp.AddEmitPass(g);
                MeshEmitFrame& emitFrame = g.PassFrameData<MeshEmitFrame>(emit);
                emitFrame.mp = &mp;
                emitFrame.push = ep0;
                emit.SetRecordFn(&RecordMeshEmit);
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            std::vector<smvk::MeshParticleGpu> fresh(mpd.maxParticles);
            if (rm.DownloadDataFromBuffer(mp.particlesBuffer,
                                          fresh.data(),
                                          sizeof(smvk::MeshParticleGpu) * mpd.maxParticles)) {
                size_t spawned = 0;
                bool unitAtEmit = true;
                for (const auto& p : fresh)
                    if (p.posLife.w > 0.0f) {
                        ++spawned;
                        const float n2 = glm::dot(p.rot, p.rot);
                        if (std::abs(n2 - 1.0f) > 1e-3f) {
                            unitAtEmit = false;
                            break;
                        }
                    }
                Check(spawned > 0, "gpu.mp-emit-only-spawned");
                Check(unitAtEmit, "gpu.mp-quaternion-unit-at-emit (pre-sim, the Shoemake form)");
            }
            // The leftover emit-only population simply rides the main
            // loop below (alive slots stay alive — every invariant the
            // loop checks is population-relative, so no reset is needed).
        }

        // The per-mesh conservative spheres (the cull's bounds table).
        glm::vec4 meshBounds[2] = {glm::vec4(0.0f, 0.1f, 0.0f, 0.6f),
                                   glm::vec4(0.0f, 0.05f, 0.0f, 0.35f)};

        // ---- run N frames of emit -> sim -> the cull chain ----
        const float dt = 1.0f / 60.0f;
        const uint32_t kFrames = 90; // 1.5s: spawn + move + expire
        uint32_t frame = 0;
        std::vector<smvk::MeshParticleGpu> poolSnap;
        std::vector<uint32_t> freeSnap;
        for (uint32_t f = 0; f < kFrames; ++f) {
            frame = f;
            mp.UpdateEmitters(rm, frame % 2, rows, 2); // the flight ring
            mp.ClearFrameChain(rm);
            // The CPU-mirror carry (the scheduling arithmetic pin).
            smvk::MeshParticlesEmitPush ep;
            ep.emitters = mp.EmittersSliceAddress(rm, frame % 2);
            ep.emitterState = mp.EmitterStateAddress(rm);
            ep.particles = mp.ParticlesAddress(rm);
            ep.freeList = mp.FreeListAddress(rm);
            ep.emitterCount = 2;
            ep.maxParticles = mpd.maxParticles;
            ep.dt = dt;
            ep.frameSeed = f * 2654435761u + 1u;
            smvk::MeshParticlesSimPush sp;
            sp.particles = mp.ParticlesAddress(rm);
            sp.freeList = mp.FreeListAddress(rm);
            sp.gravityY = -9.81f;
            sp.dt = dt;
            sp.maxParticles = mpd.maxParticles;
            smvk::MeshParticlesCullPush cp;
            cp.particles = mp.ParticlesAddress(rm);
            cp.mask = mp.MaskAddress(rm);
            cp.bins = mp.BinsAddress(rm);
            cp.renderViews = rm.GetBufferDeviceAddress(viewSlab);
            cp.renderViewIndex = 0;
            cp.cullFlags = tour::kPlacementCullFrustum;
            cp.binCount = 2;
            cp.maxParticles = mpd.maxParticles;
            cp.meshBounds[0] = meshBounds[0];
            cp.meshBounds[1] = meshBounds[1];
            smvk::MeshParticlesScatterPush scp;
            scp.particles = mp.ParticlesAddress(rm);
            scp.mask = mp.MaskAddress(rm);
            scp.bins = mp.BinsAddress(rm);
            scp.visible = mp.VisibleAddress(rm);
            scp.binCount = 2;
            scp.maxParticles = mpd.maxParticles;
            smvk::MeshParticlesPrefixPush pp;
            pp.bins = mp.BinsAddress(rm);
            pp.binCount = 2;
            tour::PlacementDrawBuildPush dbp;
            dbp.bins = mp.BinsAddress(rm);
            dbp.indirect = mp.IndirectAddress(rm);
            // The prototype table (fake geometry: 300 idx/bin) is a BDA
            // buffer uploaded by SeedIndirect once per mesh table.
            tour::PlacementIndirectCmd seeds[2] = {};
            seeds[0].indexCount = 300;
            seeds[0].firstIndex = 0;
            seeds[1].indexCount = 300;
            seeds[1].firstIndex = 64;
            if (f == 0)
                Check(mp.SeedIndirect(rm, rg, seeds, 2), "gpu.mp-seed-indirect");
            dbp.protoTable = rm.GetBufferDeviceAddress(mp.protoTableBuffer);
            dbp.protoCount = mp.protoTableCount;
            host.RunFrame([&](smvk::RenderGraph& g) {
                smvk::RenderPass& emit = mp.AddEmitPass(g);
                MeshEmitFrame& emitFrame = g.PassFrameData<MeshEmitFrame>(emit);
                emitFrame.mp = &mp;
                emitFrame.push = ep;
                emit.SetRecordFn(&RecordMeshEmit);
                smvk::RenderPass& sim = mp.AddSimPass(g);
                MeshSimFrame& simFrame = g.PassFrameData<MeshSimFrame>(sim);
                simFrame.mp = &mp;
                simFrame.push = sp;
                sim.SetRecordFn(&RecordMeshSim);
                smvk::RenderPass& cull = mp.AddCullPass(g, viewSlabL);
                MeshCullFrame& cullFrame = g.PassFrameData<MeshCullFrame>(cull);
                cullFrame.mp = &mp;
                cullFrame.push = cp;
                cull.SetRecordFn(&RecordMeshCull);
                smvk::RenderPass& pre = mp.AddPrefixPass(g);
                MeshPrefixFrame& preFrame = g.PassFrameData<MeshPrefixFrame>(pre);
                preFrame.mp = &mp;
                preFrame.push = pp;
                pre.SetRecordFn(&RecordMeshPrefix);
                smvk::RenderPass& scat = mp.AddScatterPass(g);
                MeshScatterFrame& scatFrame = g.PassFrameData<MeshScatterFrame>(scat);
                scatFrame.mp = &mp;
                scatFrame.push = scp;
                scat.SetRecordFn(&RecordMeshScatter);
                smvk::RenderPass& db = mp.AddDrawBuildPass(g);
                MeshDrawBuildFrame& dbFrame = g.PassFrameData<MeshDrawBuildFrame>(db);
                dbFrame.mp = &mp;
                dbFrame.push = dbp;
                db.SetRecordFn(&RecordMeshDrawBuild);
            });
            rm.FlushUploads();
            rm.WaitForUploads();
        }

        // ---- readback: the pool + the free list at the END ----
        poolSnap.resize(mpd.maxParticles);
        ok = rm.DownloadDataFromBuffer(
            mp.particlesBuffer, poolSnap.data(), sizeof(smvk::MeshParticleGpu) * mpd.maxParticles);
        Check(ok, "gpu.mp-pool-readback");
        freeSnap.resize(mpd.maxParticles + 1);
        ok = rm.DownloadDataFromBuffer(
            mp.freeListBuffer, freeSnap.data(), sizeof(uint32_t) * freeSnap.size());
        Check(ok, "gpu.mp-freelist-readback");

        size_t alive = 0, mesh0 = 0, mesh1 = 0;
        for (const auto& p : poolSnap)
            if (p.posLife.w > 0.0f) {
                ++alive;
                if ((uint32_t)(p.params.y + 0.5f) == 0u)
                    ++mesh0;
                else
                    ++mesh1;
            }
        Check(alive > 0, "gpu.mp-alive-nonempty");
        Check(mesh0 > 0 && mesh1 > 0, "gpu.mp-two-mesh-variants");
        // The free list + the alive population cover the pool exactly
        // (the recycle invariant: no slot is both alive AND free).
        const uint32_t freeCount = freeSnap[0];
        Check(size_t(freeCount) + alive == mpd.maxParticles, "gpu.mp-freelist-conservation");
        // A slot pushed back by death is never double-pushed: the free
        // stack holds DISTINCT slot ids (spot check the invariant).
        {
            std::vector<uint32_t> stackIds(freeSnap.begin() + 1,
                                           freeSnap.begin() + 1 + size_t(freeCount));
            std::sort(stackIds.begin(), stackIds.end());
            bool distinct = std::adjacent_find(stackIds.begin(), stackIds.end()) == stackIds.end();
            for (uint32_t s : stackIds)
                if (poolSnap[s].posLife.w > 0.0f) {
                    distinct = false;
                    break;
                }
            Check(distinct, "gpu.mp-freelist-distinct-dead");
        }

        // The MOVEMENT + the SPIN actually happened: gravity pulled the
        // population below its spawn height and the quaternions moved
        // off identity-ish norms... quaternions are unit; verify the
        // rotation CHANGED by comparing a snapshot two frames apart.
        {
            bool moved = false, spun = false;
            for (const auto& p : poolSnap)
                if (p.posLife.w > 0.0f) {
                    if (p.posLife.y < -0.05f)
                        moved = true; // gravity drop
                    if (std::abs(std::abs(p.rot.w) - 1.0f) > 1e-4f || std::abs(p.rot.x) > 1e-4f ||
                        std::abs(p.rot.y) > 1e-4f || std::abs(p.rot.z) > 1e-4f)
                        spun = true; // off identity = integrated at least once
                }
            Check(moved, "gpu.mp-gravity-moved");
            Check(spun, "gpu.mp-quaternion-spun");
            // Unit quaternions (the normalize held).
            bool unit = true;
            for (const auto& p : poolSnap)
                if (p.posLife.w > 0.0f) {
                    const float n2 = glm::dot(p.rot, p.rot);
                    if (std::abs(n2 - 1.0f) > 1e-3f) {
                        unit = false;
                        break;
                    }
                }
            Check(unit, "gpu.mp-quaternion-unit");
        }

        // The size envelope: alive sizes are between their endpoints.
        {
            bool env = true;
            for (const auto& p : poolSnap)
                if (p.posLife.w > 0.0f &&
                    (p.velSize.w > p.params.z + 1e-3f || p.velSize.w < p.params.w - 1e-3f)) {
                    env = false;
                    break;
                }
            Check(env, "gpu.mp-size-envelope");
        }

        // ---- the chain readback: bins + the indirect commands ----
        tour::PlacementBinsGpu bins;
        ok = rm.DownloadDataFromBuffer(mp.binsBuffer, &bins, sizeof(bins));
        Check(ok, "gpu.mp-bins-readback");
        Check(bins.counts[0] + bins.counts[1] == bins.total && bins.counts[0] == mesh0 &&
                  bins.counts[1] == mesh1,
              "gpu.mp-bin-counts-parity");
        Check(bins.offsets[1] == bins.counts[0], "gpu.mp-bin-offsets-parity");
        tour::PlacementIndirectCmd cmds[2];
        ok = rm.DownloadDataFromBuffer(mp.indirectBuffer, cmds, tour::kPlacementIndirectStride * 2);
        Check(ok, "gpu.mp-indirect-readback");
        Check(cmds[0].indexCount == 300 && cmds[0].firstIndex == 0 && cmds[1].indexCount == 300 &&
                  cmds[1].firstIndex == 64,
              "gpu.mp-indirect-immutable-halves");
        Check(cmds[0].instanceCount == bins.counts[0] && cmds[0].firstInstance == 0 &&
                  cmds[1].instanceCount == bins.counts[1] &&
                  cmds[1].firstInstance == bins.offsets[1],
              "gpu.mp-indirect-dynamic-halves");
        // The visible list: bin b's range holds exactly b's alive slots.
        {
            std::vector<uint32_t> vis(mpd.maxParticles, 0u);
            ok = rm.DownloadDataFromBuffer(
                mp.visibleBuffer, vis.data(), sizeof(uint32_t) * size_t(bins.total));
            Check(ok, "gpu.mp-visible-readback");
            std::vector<uint32_t> got0(vis.begin() + bins.offsets[0],
                                       vis.begin() + bins.offsets[0] + bins.counts[0]);
            std::vector<uint32_t> got1(vis.begin() + bins.offsets[1],
                                       vis.begin() + bins.offsets[1] + bins.counts[1]);
            bool idOk = true;
            for (uint32_t s : got0)
                if (poolSnap[s].posLife.w <= 0.0f ||
                    (uint32_t)(poolSnap[s].params.y + 0.5f) != 0u) {
                    idOk = false;
                    break;
                }
            for (uint32_t s : got1)
                if (poolSnap[s].posLife.w <= 0.0f ||
                    (uint32_t)(poolSnap[s].params.y + 0.5f) != 1u) {
                    idOk = false;
                    break;
                }
            Check(idOk, "gpu.mp-bin-range-identity");
        }

        // ---- the expiry proof: run PAST the lifetimes (2s more, no
        // emitters) — everything dies + recycles ----
        for (uint32_t f = 0; f < 120; ++f) {
            frame = kFrames + f;
            smvk::MeshParticleEmitterGpu off[1] = {};
            off[0].life = glm::vec4(0.6f, 0.9f, 0.0f, 0.0f); // rate 0 = off
            mp.UpdateEmitters(rm, frame % 2, off, 1);
            smvk::MeshParticlesEmitPush ep;
            ep.emitters = mp.EmittersSliceAddress(rm, frame % 2);
            ep.emitterState = mp.EmitterStateAddress(rm);
            ep.particles = mp.ParticlesAddress(rm);
            ep.freeList = mp.FreeListAddress(rm);
            ep.emitterCount = 1;
            ep.maxParticles = mpd.maxParticles;
            ep.dt = dt;
            ep.frameSeed = frame * 2654435761u + 1u;
            smvk::MeshParticlesSimPush sp;
            sp.particles = mp.ParticlesAddress(rm);
            sp.freeList = mp.FreeListAddress(rm);
            sp.gravityY = -9.81f;
            sp.dt = dt;
            sp.maxParticles = mpd.maxParticles;
            host.RunFrame([&](smvk::RenderGraph& g) {
                smvk::RenderPass& emit = mp.AddEmitPass(g);
                MeshEmitFrame& emitFrame = g.PassFrameData<MeshEmitFrame>(emit);
                emitFrame.mp = &mp;
                emitFrame.push = ep;
                emit.SetRecordFn(&RecordMeshEmit);
                smvk::RenderPass& sim = mp.AddSimPass(g);
                MeshSimFrame& simFrame = g.PassFrameData<MeshSimFrame>(sim);
                simFrame.mp = &mp;
                simFrame.push = sp;
                sim.SetRecordFn(&RecordMeshSim);
            });
            rm.FlushUploads();
            rm.WaitForUploads();
        }
        ok = rm.DownloadDataFromBuffer(
            mp.freeListBuffer, freeSnap.data(), sizeof(uint32_t) * freeSnap.size());
        Check(ok && freeSnap[0] == mpd.maxParticles, "gpu.mp-full-recycle-after-expiry");

        // ---- the SPAWN SCHEDULING arithmetic pin (the CPU mirror) ----
        {
            float carry = 0.0f;
            uint32_t totalSpawn = 0;
            for (uint32_t f = 0; f < kFrames; ++f) {
                for (int e = 0; e < 2; ++e) {
                    const uint32_t q =
                        smvk::MeshParticles::SpawnQuotaForFrame(rows[e].life.z, dt, carry, &carry);
                    totalSpawn += q;
                }
            }
            // The pool capacity caps the ACTUAL spawn (40.0+80.0)/s * 1.5s
            // = 180 quota > the cap: the conservation law, not the quota,
            // is the pin (the free-list pops refuse the excess).
            Check(totalSpawn == 180, "gpu.mp-quota-arithmetic");
        }

        mp.Destroy(rg);
    }

    // =====================================================================
    // 10) THE DRAW (the definition-of-done proof): the full stack drawn
    //    for real — a static-heap quad mesh, THREE prototype bins, the
    //    runtime's scatter + chain + a GRAPHICS PASS recording
    //    DrawIndexedIndirect per bin through the placement VS + the
    //    diagnostic unlit PS, into an external color target whose
    //    readback COUNTS the rasterized pixels. Instances -> commands ->
    //    pixels, end to end on device, ON THE FIRST ELIGIBLE FRAME (the
    //    publish frame's own draw - the stranded-upload-write class is
    //    gone by construction; the resolved note below).
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: the draw\n");
    {
        using namespace smvk::terrain;
        // Draw the front (white) quad first, then a smaller, oppositely
        // wound blue quad just below it. A two-sided draw with read-only
        // depth would show the hidden face through the white surface.
        tour::AllocateStaticVertexFmt(rm);
        auto cluster = std::make_unique<tour::WorldPage>(&rm);
        tour::MeshData up;
        up.vertices.resize(8);
        up.vertices[0].pos = glm::vec3(-0.5f, 0.0f, -0.5f);
        up.vertices[1].pos = glm::vec3(0.5f, 0.0f, -0.5f);
        up.vertices[2].pos = glm::vec3(0.5f, 0.0f, 0.5f);
        up.vertices[3].pos = glm::vec3(-0.5f, 0.0f, 0.5f);
        for (auto& v : up.vertices) {
            v.color = glm::vec4(1.0f);
            v.normal = glm::vec3(0.0f, 1.0f, 0.0f);
            v.tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
        }
        for (size_t i = 0; i < 4; ++i) {
            up.vertices[i + 4].pos = up.vertices[i].pos * 0.5f;
            up.vertices[i + 4].color = glm::vec4(0, 0, 1, 1);
            up.vertices[i].pos.y = 0.1f;
        }
        up.indices = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6};
        up.aabbMin = glm::vec3(-0.5f, 0.0f, -0.5f);
        up.aabbMax = glm::vec3(0.5f, 0.1f, 0.5f);
        const auto meshHandle = cluster->UploadMesh(up);
        Check(!meshHandle.empty(), "gpu.draw-mesh-uploaded");
        const tour::StaticMesh* mesh = cluster->staticMeshes.get(meshHandle);
        Check(mesh && !mesh->geometry.surfaces.empty(), "gpu.draw-mesh-surface");
        // The heap upload must LAND before the draw frames record (the
        // streamer defers copies; a frame that draws first reads zeros).
        rm.FlushUploads();
        rm.WaitForUploads();
        const tour::Surface& surf = mesh->geometry.surfaces[0];

        // ---- the runtime (the section-8 fake world + a 3-proto layer). ----
        TerrainHField field;
        field.meta.worldSize = 16.0f;
        field.meta.originX = -8.0f;
        field.meta.originZ = -8.0f;
        field.meta.hTileSize = 4.0f;
        field.meta.hRes = 4;
        field.meta.gBlock = 8.0f;
        field.meta.baseY = kTerrainBaseY;
        field.meta.range = kTerrainRange;
        const uint32_t nH = field.tilesPerAxis();
        field.tiles.assign(size_t(nH) * nH,
                           std::vector<uint8_t>(size_t(field.meta.hRes) * field.meta.hRes * 4, 0));
        for (uint32_t tz = 0; tz < nH; ++tz)
            for (uint32_t tx = 0; tx < nH; ++tx) {
                auto& tile = field.tiles[size_t(tz) * nH + tx];
                for (uint32_t py = 0; py < field.meta.hRes; ++py)
                    for (uint32_t pxx = 0; pxx < field.meta.hRes; ++pxx) {
                        const float h01 = (float)(tx * 4 + pxx + tz * 4 + py) / 1024.0f;
                        uint8_t r, g;
                        EncodeRG16(h01, r, g);
                        const size_t o = (size_t(py) * field.meta.hRes + pxx) * 4;
                        tile[o] = r;
                        tile[o + 1] = g;
                    }
            }
        std::vector<std::vector<uint8_t>> sTiles(2 * 2);
        const uint32_t sRes = 8;
        for (auto& t : sTiles)
            t.assign(size_t(sRes) * sRes * 4, 0);
        for (uint32_t tz = 0; tz < 2; ++tz)
            for (uint32_t tx = 0; tx < 2; ++tx) {
                auto& tile = sTiles[size_t(tz) * 2 + tx];
                for (uint32_t py = 0; py < sRes; ++py)
                    for (uint32_t pxx = 0; pxx < sRes; ++pxx) {
                        const size_t o = (size_t(py) * sRes + pxx) * 4;
                        tile[o + 0] = uint8_t((pxx * 24 + py * 8) % 256);
                        tile[o + 3] = 255;
                    }
            }
        ::tour::WorldMaskGrid maskGrid{&sTiles, 2, sRes};

        ::tour::PlacementSystem::LayerBinding lb;
        lb.programId = 404;
        lb.program.graphSeed = 4242;
        lb.program.nodeId = 1;
        lb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {20.0f, 60.0f, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        };
        lb.program.acceptIndex = 2;
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.config.candidatesPerTile = 512;
        // THREE prototypes (the exit gate: three distinct bins drawing
        // from the same generated tile) — flat quads with sizes that
        // rasterize clearly.
        ::tour::Prototype p0;
        p0.weight = 1.0f;
        p0.boundsMin = glm::vec3(-0.6f, 0.0f, -0.6f);
        p0.boundsMax = glm::vec3(0.6f, 0.3f, 0.6f);
        ::tour::Prototype p1;
        p1.weight = 1.0f;
        p1.boundsMin = glm::vec3(-0.8f, 0.0f, -0.8f);
        p1.boundsMax = glm::vec3(0.8f, 0.5f, 0.8f);
        ::tour::Prototype p2;
        p2.weight = 1.0f;
        p2.boundsMin = glm::vec3(-1.0f, 0.0f, -1.0f);
        p2.boundsMax = glm::vec3(1.0f, 0.8f, 1.0f);
        lb.prototypes.add(p0);
        lb.prototypes.add(p1);
        lb.prototypes.add(p2);
        lb.config.minScale = 1.2f;
        lb.config.maxScale = 2.4f;

        auto rt = std::make_unique<::tour::PlacementWorldRuntime>();
        rt->layer = &lb;
        rt->hfield = &field;
        rt->masks = &maskGrid;
        rt->tileSize = 8.0f;
        rt->haloMeters = 2.0f;
        rt->slotBudget = 3; // Two adjacent tiles and an unused slot in the batch test.
        rt->viewBudget = 2;
        rt->castDirectionalShadows = true;
        rt->reflectWater = true;
        rt->maxInstancesPerTile = lb.config.candidatesPerTile;
        Check(rt->Create(rm, rg), "gpu.draw-rt-create");

        // The draw programs (the placement VS + the diagnostic unlit PS).
        tour::PlacementDrawPrograms drawProgs;
        Check(drawProgs.Ensure(rm), "gpu.draw-programs");
        Check(drawProgs.depthOnly.shaderCount == 1, "gpu.draw-shadow-depth-only");
        tour::PlacementDrawPrograms surfacePrograms;
        const bool prepared = surfacePrograms.Ensure(
            rm, tour::kPlacementInstancedVsPath, tour::PlacementDrawPrograms::kSurfacePs);
        Check(prepared, "gpu.draw-surface-programs");
        if (prepared) {
            Check(!drawProgs.EnsurePlanar(rm), "gpu.draw-skip-unlit-mirror");
            Check(surfacePrograms.EnsurePlanar(rm) &&
                      surfacePrograms.planar.shaders[0].module ==
                          surfacePrograms.program.shaders[0].module &&
                      surfacePrograms.planar.shaders[1].module !=
                          surfacePrograms.program.shaders[1].module,
                  "gpu.draw-mirror-shares-vertex-only");
            for (const auto& [pass, path] :
                 {std::pair{&surfacePrograms.program, surfacePrograms.kSurfacePs},
                  std::pair{&surfacePrograms.planar, surfacePrograms.kPlanarPs},
                  std::pair{&surfacePrograms.cutoutDepth, surfacePrograms.kCutoutPs},
                  std::pair{&surfacePrograms.gbuffer, surfacePrograms.kGbufferPs}}) {
                const auto reflection = smvk::ReflectSpirvBytes(readFile(path));
                Check(reflection.valid &&
                          std::ranges::any_of(reflection.specConstants,
                                              [](const auto& c) {
                                                  return c.specId == 35 &&
                                                         c.type ==
                                                             smvk::SpirvSpecConstant::Type::UInt &&
                                                         c.hasDefault &&
                                                         c.defaultValue ==
                                                             std::vector<uint8_t>(4, 0);
                                              }),
                      "gpu.draw-solid-spirv-indexed-default");
                Check(pass->shaderCount == 2, "gpu.draw-surface-fragment");
                if (pass->shaderCount != 2)
                    continue;
                const auto& indexed = pass->shaders[1];
                auto solid = surfacePrograms.SolidFragment(indexed);
                const auto& spec = solid.specialization;
                uint32_t enabled = 0;
                if (spec && spec->data.size() == sizeof(enabled))
                    std::memcpy(&enabled, spec->data.data(), sizeof(enabled));
                Check(spec && spec->entries.size() == 1 && spec->entries[0].constantID == 35 &&
                          enabled == 1 && solid.module == indexed.module && !indexed.specialization,
                      "gpu.draw-solid-preserves-indexed-cards");
                solid.specialization = std::make_shared<smvk::ShaderSpecialization>();
                Check(surfacePrograms.SolidFragment(solid).specialization == solid.specialization,
                      "gpu.draw-solid-keeps-specialization");
            }
            Check(!surfacePrograms.SolidFragment(drawProgs.program.shaders[1]).specialization &&
                      !surfacePrograms.SolidFragment(surfacePrograms.program.shaders[0])
                           .specialization,
                  "gpu.draw-solid-skips-unrelated-shaders");
        }
        surfacePrograms.Destroy();
        Check(surfacePrograms.planar.shaderCount == 0 && surfacePrograms.planarModule.empty(),
              "gpu.draw-mirror-retired");

        // ---- a REAL camera: a perspective + look-at over the tile ----
        // (the tile lives at y ~ -33..-28 on [0,8]^2; the eye hovers 14m
        // above, looking down-forward; the Vulkan Y flip baked in.)
        const glm::vec3 eye(4.0f, -18.0f, -3.0f);
        const glm::vec3 at(4.0f, -30.0f, 4.0f);
        // Vulkan reversed Z, matching the placement pipeline and zero clear.
        glm::mat4 proj = glm::perspectiveRH_ZO(1.0f, 1.0f, 100.0f, 0.5f);
        proj[1][1] *= -1.0f; // the Vulkan clip-space Y flip
        const glm::mat4 view = glm::lookAt(eye, at, glm::vec3(0.0f, 1.0f, 0.0f));
        const glm::mat4 viewProj = proj * view;
        // The cull planes: derive the six frustum planes from viewProj
        // (rows of the composition; generous inward normals).
        std::vector<float> slabBytes(64, 0.0f);
        auto putMatSlab = [&](size_t base, const glm::mat4& m) {
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    slabBytes[base + c * 4 + r] = m[c][r];
        };
        putMatSlab(0, viewProj);                // m_viewProjectionMatrix
        putMatSlab(16, glm::inverse(viewProj)); // m_inverseViewProjectionMatrix
        {
            const glm::vec4 rows[4] = {
                glm::vec4(viewProj[0][0], viewProj[1][0], viewProj[2][0], viewProj[3][0]),
                glm::vec4(viewProj[0][1], viewProj[1][1], viewProj[2][1], viewProj[3][1]),
                glm::vec4(viewProj[0][2], viewProj[1][2], viewProj[2][2], viewProj[3][2]),
                glm::vec4(viewProj[0][3], viewProj[1][3], viewProj[2][3], viewProj[3][3])};
            // The inward half-spaces: w + row (near), w - row (far) per axis.
            for (int p = 0; p < 3; ++p) {
                glm::vec4 lo = rows[3] + rows[p];
                glm::vec4 hi = rows[3] - rows[p];
                const float nlo = glm::length(glm::vec3(lo));
                const float nhi = glm::length(glm::vec3(hi));
                for (int k = 0; k < 4; ++k) {
                    slabBytes[32 + (p * 2 + 0) * 4 + k] = lo[k] / nlo;
                    slabBytes[32 + (p * 2 + 1) * 4 + k] = hi[k] / nhi;
                }
            }
        }
        // View 0 is the visible reference. View 1 (camera) and two of
        // the four cascades at base 2 reject the entire tile.
        slabBytes.resize(6 * 64);
        for (size_t i = 1; i < 6; ++i) {
            std::copy_n(slabBytes.begin(), 64, slabBytes.begin() + i * 64);
            if (i == 1 || i == 3 || i == 4)
                slabBytes[i * 64 + 32 + 3] = -1000.0f;
        }
        smvk::Holder<smvk::BufferHandle> drawSlab = rm.CreateBuffer(
            sizeof(float) * slabBytes.size(), smvk::BufferType_Storage, "placement draw view slab");
        Check(!drawSlab.empty(), "gpu.draw-view-slab");
        smvk::LogicalBufferHandle drawSlabL =
            rg.AddExternalBuffer(drawSlab, "placement draw view slab");
        Check(!drawSlabL.empty(), "gpu.draw-view-logical");
        rm.UploadDataToBuffer(drawSlab,
                              slabBytes.data(),
                              sizeof(float) * slabBytes.size(),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead,
                              0,
                              0);

        // ---- the external color target (the readback proof surface). ----
        const uint32_t targetW = 256, targetH = 256;
        smvk::ImageCreateInfo ci{};
        ci.extent = {targetW, targetH, 1};
        ci.format = smvk::Format::RGBA8_UNorm;
        ci.usage = smvk::ImageUsage::ColorAttachment | smvk::ImageUsage::TransferSrc;
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.name = "placement draw target";
        smvk::Holder<smvk::ImageHandle> target = rm.CreateImage(ci, nullptr);
        Check(!target.empty(), "gpu.draw-target-created");
        const smvk::ImageViewCreateInfo vci{
            .viewType = smvk::ImageViewType::View2D,
            .format = smvk::Format::RGBA8_UNorm,
            .subresourceRange = {smvk::ImageAspect::Color, 0, 1, 0, 1},
            .name = "placement draw target view",
        };
        smvk::Holder<smvk::ImageViewHandle> targetView = rm.CreateImageView(target, vci);
        Check(!targetView.empty(), "gpu.draw-target-view");
        smvk::LogicalImageViewHandle targetLogical = rg.AddExternalImageView(
            targetView, smvk::Format::RGBA8_UNorm, "placement draw target view");
        Check(!targetLogical.empty(), "gpu.draw-target-logical");

        smvk::ImageCreateInfo depthInfo = ci;
        depthInfo.format = smvk::Format::D32_Float;
        depthInfo.usage = smvk::ImageUsage::DepthStencilAttachment;
        depthInfo.name = "placement draw depth";
        auto depth = rm.CreateImage(depthInfo, nullptr);
        Check(!depth.empty(), "gpu.draw-depth-created");
        smvk::ImageViewCreateInfo depthVci = vci;
        depthVci.format = depthInfo.format;
        depthVci.subresourceRange = {smvk::ImageAspect::Depth, 0, 1, 0, 1};
        depthVci.name = "placement draw depth view";
        auto depthView = rm.CreateImageView(depth, depthVci);
        Check(!depthView.empty(), "gpu.draw-depth-view");
        const auto depthLogical =
            rg.AddExternalImageView(depthView, depthInfo.format, depthVci.name);
        Check(!depthLogical.empty(), "gpu.draw-depth-logical");

        // The prototype table (the static command halves): the SAME two-quad
        // mesh for the three prototype bins (indexCount 12, the heap's
        // firstIndex/baseVertex). Registered as METADATA before the first
        // chain records (SeedIndirect caches it; draw-build push-carries
        // it — no GPU seed upload exists).
        const auto fillSeeds = [&](::tour::PlacementIndirectCmd* seeds) {
            for (int p = 0; p < 3; ++p) {
                seeds[p].indexCount = uint32_t(up.indices.size());
                seeds[p].firstIndex = surf.firstIndex;
                seeds[p].vertexOffset = surf.baseVertex;
            }
        };

        // Seed the prototype table BEFORE the first chain record: frame 1's
        // cull + draw-build both read its BDA (bounds/distance + index ranges).
        {
            ::tour::PlacementIndirectCmd seeds[3];
            fillSeeds(seeds);
            Check(rt->SeedIndirect(rm, rg, 0, seeds, 3), "gpu.draw-seed-indirect");
        }

        // ---- frame 1: the scatter + the chain (the tile publishes). ----
        ::tour::DependencyVersions deps;
        const glm::vec4 interest[1] = {glm::vec4(0.0f, 0.0f, 8.0f, 8.0f)};
        host.RunFrame([&](smvk::RenderGraph& g) {
            rt->BeginFrame(rm, g, interest, 1, deps);
            rt->RecordCullChain(rm,
                                g,
                                0,
                                drawSlabL,
                                rm.GetBufferDeviceAddress(drawSlab),
                                0,
                                glm::vec3(eye),
                                ::tour::kPlacementCullFrustum);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        // ---- frame 2: the chain re-runs (the idle tile, no re-dispatch)
        // + THE DRAW into the external target. ----
        int32_t drawSlot = -1;
        const auto recordDrawFrame = [&](smvk::RenderGraph& g) {
            rt->BeginFrame(rm, g, interest, 1, deps);
            // The prototype table was seeded before frame 1 (the seed-once-
            // at-init contract); the chain's cull + draw-build read its BDA.
            rt->RecordCullChain(rm,
                                g,
                                0,
                                drawSlabL,
                                rm.GetBufferDeviceAddress(drawSlab),
                                0,
                                glm::vec3(eye),
                                ::tour::kPlacementCullFrustum);
            for (size_t s = 0; s < rt->active.size(); ++s)
                if (rt->active[s].published) {
                    drawSlot = int32_t(s);
                    break;
                }
            if (drawSlot < 0)
                return;
            const ::tour::PlacementVisibleSet* vs = rt->VisSet(drawSlot);
            smvk::RenderPass& draw = g.AddPass("PlacementDraw");
            draw.SetOffset(0, 0);
            draw.SetExtent({targetW, targetH});
            draw.SetColor({targetLogical},
                          smvk::AttachmentLoadOp::Clear,
                          smvk::AttachmentStoreOp::Store,
                          smvk::ClearColor(0.1f, 0.2f, 0.3f, 1.0f));
            draw.SetDepth(depthLogical,
                          smvk::AttachmentLoadOp::Clear,
                          smvk::AttachmentStoreOp::DontCare,
                          smvk::ClearDepthStencil(0, 0));
            // The ordering edges: the draw reads the chain's outputs.
            // TWO hint shapes (the production pairing rule, gfx_types'
            // AddConsumeHints): the indirect COMMAND fetch runs at the
            // fixed-function DRAW_INDIRECT stage — the engine's
            // AllGraphics maps to the SHADER-stage union only and NEVER
            // includes it, so IndirectCommandRead MUST pair with
            // PipelineStageBit_DrawIndirect (an AllGraphics hint here
            // leaves the command fetch unsynchronized: the first frame's
            // draw reads a stale instanceCount and silently no-ops until
            // the next frame's ALL_COMMANDS timeline wait heals it — the
            // residual one-frame lag caught here). The VS's BDA fetches
            // (visible + instances) are plain shader reads.
            smvk::BufferSyncRequest shaderRead{};
            shaderRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
            shaderRead.barrierMasks.stageMask = smvk::PipelineStageBit_AllGraphics;
            draw.AddBufferHint(rt->pass.instanceLogicals[size_t(drawSlot)], shaderRead);
            draw.AddBufferHint(vs->maskL, shaderRead);
            draw.AddBufferHint(vs->binsL, shaderRead);
            draw.AddBufferHint(vs->visibleL, shaderRead);
            smvk::BufferSyncRequest indirectRead{};
            indirectRead.barrierMasks.accessMask = smvk::AccessFlags::IndirectCommandRead;
            indirectRead.barrierMasks.stageMask = smvk::PipelineStageBit_DrawIndirect;
            draw.AddBufferHint(vs->indirectL, indirectRead);
            const ::tour::PlacementVsPush tail{
                vs->VisibleAddress(rm),
                rt->pass.TileInstancesAddress(rm, uint32_t(drawSlot)),
                rm.GetBufferDeviceAddress(drawSlab),
                0u,
                0u};
            // CAPTURE DISCIPLINE: the graph executes AFTER this record
            // callback returns (GpuHost::RunFrame -> rg->Execute), so the
            // recording lambda must own everything it touches that lives
            // in THIS scope — the push tail by value, the indirect buffer
            // handle by value, the program by pointer to the test-scope
            // holder. Capturing them by reference leaves the push reading
            // a dead stack slot (the garbage-addresses -> zero-pixels
            // bug this test was built to catch).
            const smvk::BufferHandle indirectBuf = vs->IndirectBuffer();
            smvk::ShaderProgram* const program = &drawProgs.program;
            DrawFrame& frame = g.PassFrameData<DrawFrame>(draw);
            frame.program = program;
            frame.tail = tail;
            frame.indirectBuf = indirectBuf;
            draw.SetRecordFn(&RecordDraw);
        };
        // ONE draw frame IS the whole proof now. The tile published in
        // frame 1; THIS frame's draw-build writes the COMPLETE commands
        // (the prototype table rides its push — no seed upload exists
        // anywhere) and the draw rasterizes IN THE SAME FRAME.
        //
        //   RESOLVED (the stranded-upload write): the pre-PR1 shape —
        //   a TRANSFER-scoped seed UPLOAD feeding a buffer drawbuild
        //   re-wrote at COMPUTE scope in the same frame — left the
        //   upload's write scope stranded from the draw's barrier (the
        //   graph's per-buffer state tracks only the LAST write's
        //   scope; memory dependencies are not transitive), so the
        //   publish frame's draw read a stale indexCount and silently
        //   no-op'd; only the NEXT frame's timeline wait healed it.
        //   Drawbuild now owns the FULL command (single-scope COMPUTE
        //   writer, complete barrier by construction) — see todo.txt.
        //   THE FIRST-FRAME PIXELS BELOW ARE THE REGRESSION: any return
        //   of split ownership re-introduces the one-frame lag here.
        host.RunFrame(recordDrawFrame);
        rm.FlushUploads();
        rm.WaitForUploads();

        Check(drawSlot >= 0, "gpu.draw-tile-published");

        // ---- the readback: the commands + the rasterized pixels. ----
        if (drawSlot >= 0) {
            const ::tour::PlacementVisibleSet* vs = rt->VisSet(size_t(drawSlot));
            ::tour::PlacementBinsGpu bins;
            ok = rm.DownloadDataFromBuffer(vs->bins, &bins, sizeof(bins));
            Check(ok, "gpu.draw-bins-readback");
            Check(bins.total > 0, "gpu.draw-visible-nonempty");
            // The FIRST-ELIGIBLE-FRAME commands: every bin's command is
            // COMPLETE — the static halves from the push-carried table
            // (the known fixture: the quad's 6 indices at the heap's
            // firstIndex/baseVertex) + the dynamic halves from this
            // frame's bins.
            ::tour::PlacementIndirectCmd cmds[3];
            ok =
                rm.DownloadDataFromBuffer(vs->indirect, cmds, ::tour::kPlacementIndirectStride * 3);
            Check(ok, "gpu.draw-cmd-readback");
            Check(up.indices.size() == 12, "gpu.draw-fixture-two-quads");
            bool cmdsOk = true;
            for (int p = 0; p < 3; ++p) {
                if (cmds[p].indexCount != up.indices.size() ||
                    cmds[p].firstIndex != surf.firstIndex ||
                    cmds[p].vertexOffset != surf.baseVertex)
                    cmdsOk = false; // the push-carried prototype table
                if (cmds[p].instanceCount != bins.counts[p] ||
                    cmds[p].firstInstance != bins.offsets[p])
                    cmdsOk = false; // this frame's bins (cull + prefix)
            }
            Check(cmdsOk, "gpu.draw-first-frame-commands-complete");
            std::fprintf(stderr,
                         "[place-gpu] draw first frame: "
                         "cmd0 {idx=%u inst=%u fi=%u vo=%d firstInstance=%u}\n",
                         cmds[0].indexCount,
                         cmds[0].instanceCount,
                         cmds[0].firstIndex,
                         cmds[0].vertexOffset,
                         cmds[0].firstInstance);
            std::vector<uint8_t> px(size_t(targetW) * targetH * 4, 0);
            ok = rm.DownloadDataFromImage(
                target, smvk::ImageLayout::ColorAttachmentOptimal, px.data(), px.size());
            Check(ok, "gpu.draw-target-readback");
            size_t lit = 0, firstLit = SIZE_MAX, hidden = 0;
            for (size_t i = 0; i + 3 < px.size(); i += 4) {
                // The clear (0.1, 0.2, 0.3) -> (25, 51, 76); a drawn pixel
                // is the white*shade quad (>= 140 on R).
                if (px[i] > 100) {
                    ++lit;
                    if (firstLit == SIZE_MAX)
                        firstLit = i;
                }
                if (px[i + 2] > 100 && px[i] < 20)
                    ++hidden;
            }
            Check(lit > 100, "gpu.draw-first-frame-pixels");
            Check(hidden == 0, "gpu.draw-rear-face-occluded");
            if (lit > 0)
                std::fprintf(stderr,
                             "[place-gpu] draw: %zu/%zu pixels lit"
                             " (bins %u+%u+%u, first rgb %u,%u,%u)\n",
                             lit,
                             px.size() / 4,
                             bins.counts[0],
                             bins.counts[1],
                             bins.counts[2],
                             px[firstLit],
                             px[firstLit + 1],
                             px[firstLit + 2]);
            // THREE bins drew: every bin with a nonzero count contributed
            // pixels (the commands drove real rasterization).
            const uint32_t drawingBins =
                uint32_t((bins.counts[0] > 0) + (bins.counts[1] > 0) + (bins.counts[2] > 0));
            Check(drawingBins >= 2, "gpu.draw-multiple-bins-drew");
            Check(bins.counts[0] + bins.counts[1] + bins.counts[2] == bins.total,
                  "gpu.draw-bin-sum-parity");
        }

        // ---- THE CHANGED-PROTOTYPE-TABLE regression: re-registering the
        // metadata reaches the NEXT recorded frame (the push capture is
        // by value at recording time; an already-recorded frame is
        // immune by design). Draw only the rear face in bin 1 as a
        // positive control that the hidden blue geometry really rasterizes.
        if (drawSlot >= 0) {
            ::tour::PlacementIndirectCmd seeds2[3];
            fillSeeds(seeds2);
            seeds2[1].firstIndex = surf.firstIndex + 6;
            seeds2[1].indexCount = 6;
            Check(rt->SeedIndirect(rm, rg, 0, seeds2, 3), "gpu.draw-table-reregistered");
            host.RunFrame(recordDrawFrame);
            rm.FlushUploads();
            rm.WaitForUploads();
            const ::tour::PlacementVisibleSet* vs = rt->VisSet(size_t(drawSlot));
            ::tour::PlacementIndirectCmd cmds[3];
            ok =
                rm.DownloadDataFromBuffer(vs->indirect, cmds, ::tour::kPlacementIndirectStride * 3);
            Check(ok, "gpu.draw-changed-table-readback");
            Check(cmds[0].firstIndex == surf.firstIndex &&
                      cmds[1].firstIndex == surf.firstIndex + 6 &&
                      cmds[2].firstIndex == surf.firstIndex && cmds[1].indexCount == 6,
                  "gpu.draw-changed-table-seen");
            // Stability: the frame after the change still rasterizes.
            std::vector<uint8_t> px(size_t(targetW) * targetH * 4, 0);
            Check(rm.DownloadDataFromImage(
                      target, smvk::ImageLayout::ColorAttachmentOptimal, px.data(), px.size()),
                  "gpu.draw-changed-table-readback-pixels");
            size_t lit = 0, blue = 0;
            for (size_t i = 0; i + 3 < px.size(); i += 4) {
                if (px[i] > 100)
                    ++lit;
                if (px[i + 2] > 100 && px[i] < 20)
                    ++blue;
            }
            Check(lit > 100, "gpu.draw-changed-table-pixels");
            Check(blue > 0, "gpu.draw-rear-face-visible-without-front");

            // Save the reference bins for the two matching light views.
            const uint32_t total =
                cmds[0].instanceCount + cmds[1].instanceCount + cmds[2].instanceCount;
            std::vector<uint32_t> reference(total);
            Check(total && rm.DownloadDataFromBuffer(
                               vs->visible, reference.data(), total * sizeof(uint32_t)),
                  "gpu.placement-shadow-reference");
            auto sortBins = [&](std::vector<uint32_t>& indices) {
                for (const auto& bin : cmds) {
                    if (uint64_t(bin.firstInstance) + bin.instanceCount > indices.size())
                        return false;
                    auto first = indices.begin() + bin.firstInstance;
                    std::sort(first, first + bin.instanceCount);
                }
                return true;
            };
            Check(sortBins(reference), "gpu.placement-shadow-reference-offsets");
            // Same resident instances, disjoint camera/cascade results in
            // one frame. A camera-only list loses these off-screen casters.
            host.RunFrame([&](smvk::RenderGraph& g) {
                rt->BeginFrame(rm, g, interest, 1, deps);
                const auto views = rm.GetBufferDeviceAddress(drawSlab);
                rt->RecordCullChain(
                    rm, g, 0, drawSlabL, views, 1, eye, tour::kPlacementCullFrustum);
                Check(rt->RecordAuxiliaryCulls(rm, g, 1, drawSlabL, views, 2, 4, eye, 0),
                      "gpu.placement-independent-shadow-culls");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            auto emptyView = [&](smvk::BufferHandle buffer, size_t offset) {
                tour::PlacementIndirectCmd commands[3]{};
                Check(rm.DownloadDataFromBuffer(buffer, commands, sizeof(commands), offset),
                      "gpu.placement-shadow-indirect-readback");
                return !commands[0].instanceCount && !commands[1].instanceCount &&
                       !commands[2].instanceCount;
            };
            const auto& shadow = rt->shadowSets[drawSlot * rt->viewBudget + 1];
            Check(emptyView(rt->VisSet(drawSlot)->indirect, 0),
                  "gpu.placement-camera-rejects-tile");
            Check(emptyView(shadow.indirect, shadow.CommandOffset(1)) &&
                      emptyView(shadow.indirect, shadow.CommandOffset(2)),
                  "gpu.placement-shadow-rejects-outside-cascade");
            // The mirror occupies the fifth slice, with a non-contiguous
            // view index outside the light's four-view range.
            for (uint32_t ci : {0u, 3u, 4u}) {
                tour::PlacementIndirectCmd commands[3]{};
                Check(rm.DownloadDataFromBuffer(
                          shadow.indirect, commands, sizeof(commands), shadow.CommandOffset(ci)) &&
                          std::memcmp(commands, cmds, sizeof(commands)) == 0,
                      "gpu.placement-shadow-prototype-commands");
                std::vector<uint32_t> indices(total);
                Check(rm.DownloadDataFromBuffer(shadow.visible,
                                                indices.data(),
                                                total * sizeof(uint32_t),
                                                ci * rt->maxInstancesPerTile * sizeof(uint32_t)) &&
                          sortBins(indices) && indices == reference,
                      "gpu.placement-offscreen-casters-retained");
            }
            // Without light views the mirror must start at slice zero
            // and replace the old command even when everything is culled.
            host.RunFrame([&](smvk::RenderGraph& g) {
                rt->BeginFrame(rm, g, interest, 1, deps);
                Check(rt->RecordAuxiliaryCulls(rm,
                                               g,
                                               1,
                                               drawSlabL,
                                               rm.GetBufferDeviceAddress(drawSlab),
                                               UINT32_MAX,
                                               0,
                                               eye,
                                               1),
                      "gpu.placement-mirror-without-light");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            Check(emptyView(shadow.indirect, 0), "gpu.placement-mirror-clears-stale-slice");

            // Compare both rows against the independent camera path. The
            // previously empty mirror slice must be rewritten on this flight.
            const glm::vec4 pair(-8.f, 0.f, 8.f, 8.f);
            host.RunFrame([&](smvk::RenderGraph& g) {
                rt->BeginFrame(rm, g, &pair, 1, deps);
                const auto views = rm.GetBufferDeviceAddress(drawSlab);
                rt->RecordCullChain(
                    rm, g, 0, drawSlabL, views, 0, eye, tour::kPlacementCullFrustum);
                Check(rt->RecordAuxiliaryCulls(rm, g, 1, drawSlabL, views, 2, 4, eye, 0),
                      "gpu.placement-batched-shadow-culls");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            uint32_t populated = 0;
            for (size_t s = 0; s < rt->active.size(); ++s) {
                if (!rt->active[s].published)
                    continue;
                const auto& aux = rt->shadowSets[s * rt->viewBudget + 1];
                tour::PlacementIndirectCmd camera[3]{}, mirror[3]{};
                Check(rm.DownloadDataFromBuffer(
                          rt->VisSet(int32_t(s))->indirect, camera, sizeof(camera)) &&
                          rm.DownloadDataFromBuffer(
                              aux.indirect, mirror, sizeof(mirror), aux.CommandOffset(4)) &&
                          std::memcmp(camera, mirror, sizeof(camera)) == 0,
                      "gpu.placement-batched-mirror-matches-camera");
                Check(emptyView(aux.indirect, aux.CommandOffset(1)),
                      "gpu.placement-batched-empty-cascade");
                if (camera[0].instanceCount || camera[1].instanceCount || camera[2].instanceCount)
                    ++populated;
            }
            Check(populated == 2 && rt->shadowBatches[1].tiles.size() == 2,
                  "gpu.placement-batch-only-published-tiles");

            // Republish the same commands with optional seasonal ranges.
            // Reuse the above three single-LOD bins and two populated tiles.
            // Only the metadata and the flight's simulated snow line change.
            rt->canopy = true;
            rt->seasonal[1] = {3, 3, 6, 6};
            Check(rt->SeedIndirect(rm, rg, 0, seeds2, 3), "gpu.placement-season-reregistered");
            auto checkSeason = [&](float line, uint32_t expected) {
                rt->ground[1].snowLine = line;
                host.RunFrame([&](smvk::RenderGraph& g) {
                    Check(
                        rt->RecordAuxiliaryCulls(
                            rm, g, 1, drawSlabL, rm.GetBufferDeviceAddress(drawSlab), 2, 4, eye, 0),
                        "gpu.placement-season-shadow-cull");
                });
                rm.FlushUploads();
                rm.WaitForUploads();
                for (uint32_t slice : {0u, 3u, 4u}) {
                    tour::PlacementIndirectCmd rows[3]{};
                    if (!rm.DownloadDataFromBuffer(
                            shadow.indirect, rows, sizeof(rows), shadow.CommandOffset(slice)) ||
                        rows[1].indexCount != expected || !rows[1].instanceCount ||
                        rows[1].firstIndex != seeds2[1].firstIndex ||
                        rows[0].indexCount != seeds2[0].indexCount)
                        return false;
                }
                return true;
            };
            Check(checkSeason(0.f, 3), "gpu.placement-summer-shadow-and-mirror");
            Check(checkSeason(-1.f, 6), "gpu.placement-no-ground-full-shadow-and-mirror");
            rt->seasonal[1] = {};
            Check(rt->SeedIndirect(rm, rg, 0, seeds2, 3) && checkSeason(0.f, 6),
                  "gpu.placement-season-clear-cached-ranges");

            // Static placements have no card bin. In particular three
            // prototypes do not mean one species with three LOD levels.
            std::array<tour::PlacementMeshSource, 3> sources{};
            for (uint32_t i = 0; i < sources.size(); ++i)
                sources[i] = {i, 4, {}, 33};
            Check(tour::CanBatchOpaque(sources, 3, 3, 9, 9) &&
                      !tour::CanBatchOpaque(sources, 3, 3, 9, 8) &&
                      !tour::CanBatchOpaque(sources, 3, 3, 8, 9) &&
                      !tour::CanBatchOpaque(sources, 2, 3, 9, 9) &&
                      !tour::CanBatchOpaque(sources, 3, UINT32_MAX, UINT32_MAX, UINT32_MAX),
                  "gpu.opaque-batch-limits");
            sources[2] = {};
            Check(!tour::CanBatchOpaque(sources, 3, 3, 9, 9), "gpu.opaque-batch-incomplete-layer");
            rt->Destroy(rg);
            rt->canopy = false;
            rt->requestMesh = true;
            Check(rt->Create(rm, rg) && !rt->SeedIndirect(rm, rg, 0, seeds2, 2) &&
                      rt->SeedIndirect(rm, rg, 0, seeds2, 3) && rt->SolidBins() == 3 &&
                      rt->VisibleStride() == rt->maxInstancesPerTile && !rt->CanopyLodFlag(),
                  "gpu.opaque-batch-no-card-or-lod-duplication");
            // Only exercise the command producer. No mesh graphics support
            // is required to verify the camera, cascades and reflection.
            for (uint32_t bin = 0; bin < 3; ++bin)
                rt->meshTable.ranges[bin] = {100u * bin, 33u + bin};
            const auto staticBatch = [&](bool mesh) {
                rt->meshPrograms = mesh ? &drawProgs : nullptr;
                host.RunFrame([&](smvk::RenderGraph& g) {
                    rt->BeginFrame(rm, g, &pair, 1, deps);
                    const auto views = rm.GetBufferDeviceAddress(drawSlab);
                    rt->RecordCullChain(
                        rm, g, 0, drawSlabL, views, 0, eye, tour::kPlacementCullFrustum);
                    Check(rt->RecordAuxiliaryCulls(rm, g, 0, drawSlabL, views, 2, 4, eye, 0),
                          "gpu.opaque-batch-aux");
                });
                rm.FlushUploads();
                rm.WaitForUploads();
                const auto& camera = rt->cameraBatches.at(0);
                const auto& aux = rt->shadowBatches.at(0);
                uint32_t mainCounts[2]{}, mirrorCounts[2]{}, emptyCounts[2]{};
                return camera.tiles.size() == 2 && aux.tiles.size() == 2 &&
                       (rt->CheckPackedDraws(rm, camera, 1, false) > 0) == mesh &&
                       (rt->CheckPackedDraws(rm, aux, 1, true) > 0) == mesh &&
                       rm.DownloadDataFromBuffer(camera.packed, mainCounts, sizeof(mainCounts)) &&
                       rm.DownloadDataFromBuffer(
                           aux.packed, mirrorCounts, sizeof(mirrorCounts), 4 * aux.viewStride) &&
                       rm.DownloadDataFromBuffer(
                           aux.packed, emptyCounts, sizeof(emptyCounts), aux.viewStride) &&
                       mainCounts[0] && mainCounts[0] == mirrorCounts[0] && !mainCounts[1] &&
                       !mirrorCounts[1] && !emptyCounts[0] && !emptyCounts[1];
            };
            Check(staticBatch(true), "gpu.opaque-batch-task-stream-camera-and-mirror");
            Check(staticBatch(false), "gpu.opaque-batch-indexed-residency-fallback");
            rt->canopy = true;

            // Recreate with an octahedral LOD and two residents in three
            // slots. Check both material streams and all five auxiliary
            // slices, then reject the entire previous camera list.
            rt->Destroy(rg);
            rt->octahedralMaterial = 1;
            rt->batchCanopy = true;
            rt->requestMesh = true;
            rt->requestCardMesh = true;
            tour::PlacementIndirectCmd lods[9]{};
            for (size_t i = 0; i < 9; ++i) {
                lods[i] = seeds2[i % 3];
                lods[i].firstIndex += uint32_t(i) * 12;
            }
            Check(rt->Create(rm, rg) && rt->vis.empty() && rt->shadowSets.empty() &&
                      !rt->SeedIndirect(rm, rg, 0, lods, 8) && rt->SeedIndirect(rm, rg, 0, lods, 9),
                  "gpu.canopy-batch-recreate");
            auto checkBatch = [&](uint32_t viewIndex, glm::vec3 origin, bool distant) {
                host.RunFrame([&](smvk::RenderGraph& g) {
                    rt->BeginFrame(rm, g, &pair, 1, deps);
                    const auto views = rm.GetBufferDeviceAddress(drawSlab);
                    rt->RecordCullChain(
                        rm, g, 0, drawSlabL, views, viewIndex, origin, tour::kPlacementCullFrustum);
                    Check(rt->RecordAuxiliaryCulls(rm, g, 0, drawSlabL, views, 2, 4, origin, 0),
                          "gpu.canopy-batch-aux");
                });
                rm.FlushUploads();
                rm.WaitForUploads();
                const auto& camera = rt->cameraBatches.at(0);
                const auto& aux = rt->shadowBatches.at(0);
                const auto mainTaskTriangles = rt->CheckPackedDraws(rm, camera, 1, false);
                const auto auxTaskTriangles = rt->CheckPackedDraws(rm, aux, 1, true);
                const bool hasSolidTasks = rt->meshPrograms && !distant;
                Check((mainTaskTriangles > 0) == (hasSolidTasks && viewIndex == 0) &&
                          (auxTaskTriangles > 0) == hasSolidTasks,
                      "gpu.canopy-task-count-excludes-cards-and-indexed");
                uint32_t draws[2]{}, reflected[2]{};
                if (camera.tiles.size() != 2 || aux.tiles.size() != 2 ||
                    !rm.DownloadDataFromBuffer(camera.packed, draws, sizeof(draws)) ||
                    !rm.DownloadDataFromBuffer(
                        aux.packed, reflected, sizeof(reflected), 4 * aux.viewStride))
                    return false;
                return reflected[distant] > 0 && !reflected[!distant] &&
                       (viewIndex ? !draws[0] && !draws[1]
                                  : std::memcmp(draws, reflected, sizeof(draws)) == 0);
            };
            Check(checkBatch(0, eye, false), "gpu.canopy-batch-near");
            // View zero is also the mirror. It has the same frustum and
            // never sorts, so it supplies an independent membership oracle
            // including the packed incoming LOD bit and coverage byte.
            auto cameraOrder = [&](glm::vec3 origin, bool requireFade) {
                const auto& camera = rt->cameraBatches.at(0);
                const auto& aux = rt->shadowBatches.at(0);
                const auto stride = rt->VisibleStride();
                bool crossedBucket = false, fading = false;
                uint32_t row = 0;
                for (uint32_t slot = 0; slot < rt->active.size(); ++slot) {
                    const auto& tile = rt->active[slot];
                    if (!tile.published || !(tile.viewMask & 1u))
                        continue;
                    if (row >= camera.tiles.size() || row >= aux.tiles.size() ||
                        aux.tiles[row].instances != camera.tiles[row].instances)
                        return false;
                    std::vector<tour::RenderInstance> source;
                    if (rt->pass.DownloadTile(rm, slot, source, rt->maxInstancesPerTile) ==
                        UINT32_MAX)
                        return false;
                    const auto readSlice = [&](const auto& batch,
                                               uint32_t view,
                                               auto& cmds,
                                               auto& visible) {
                        size_t slice = row * batch.slices + view;
                        return rm.DownloadDataFromBuffer(batch.raw,
                                                         cmds,
                                                         sizeof(cmds),
                                                         slice * rt->BatchBins * sizeof(cmds[0])) &&
                               rm.DownloadDataFromBuffer(
                                   batch.visible,
                                   visible.data(),
                                   stride * sizeof(uint32_t),
                                   batch.tiles[row].visible -
                                       rm.GetBufferDeviceAddress(batch.visible) +
                                       batch.VisibleSlice(row, view) * stride * sizeof(uint32_t));
                    };
                    tour::PlacementIndirectCmd draws[9]{}, reflected[9]{};
                    std::vector<uint32_t> mainIds(stride), mirrorIds(stride);
                    if (!readSlice(camera, 0, draws, mainIds) ||
                        !readSlice(aux, 4, reflected, mirrorIds))
                        return false;
                    uint32_t offset = 0;
                    for (size_t bin = 0; bin < 9; ++bin) {
                        const auto count = draws[bin].instanceCount;
                        if (count != reflected[bin].instanceCount || count > stride - offset)
                            return false;
                        uint32_t prev = 0;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint32_t packed = mainIds[offset + i], id = packed & 65535u;
                            if (id >= source.size())
                                return false;
                            fading |= (packed >> 24u) != 0;
                            auto delta = source[id].position - origin;
                            auto q = glm::ivec3(delta * 8.f);
                            float d2 = float(q.x * q.x + q.y * q.y + q.z * q.z);
                            uint32_t key = std::bit_cast<uint32_t>(std::max(256.f, d2)) >> 22u;
                            if (i && key < prev)
                                return false;
                            crossedBucket |= i && key > prev;
                            prev = key;
                        }
                        auto a = mainIds.begin() + offset, b = mirrorIds.begin() + offset;
                        std::sort(a, a + count);
                        std::sort(b, b + count);
                        if (!std::equal(a, a + count, b) ||
                            std::adjacent_find(a, a + count) != a + count)
                            return false;
                        offset += count;
                    }
                    ++row;
                }
                return row == 2 && (requireFade ? fading : crossedBucket);
            };
            Check(cameraOrder(eye, false), "gpu.camera-canopy-ordered-source-slots");
            const glm::vec3 transitionEye = eye + glm::vec3(48, 0, 0);
            Check(checkBatch(0, transitionEye, false) && cameraOrder(transitionEye, true),
                  "gpu.camera-canopy-ordered-crossfade-preserves-both-tiers");
            // All hardware can exercise the compute producer, even without
            // mesh shaders. The fixture never issues a graphics draw.
            Check(tour::PlacementMeshSample(0, 0, 1) == UINT64_MAX &&
                      tour::PlacementMeshSample(59, 0, 4) == UINT64_MAX &&
                      tour::PlacementMeshSample(60, 0, 0) == UINT64_MAX &&
                      tour::PlacementMeshSample(60, 4, 4) == UINT64_MAX,
                  "gpu.canopy-query-skips-empty-and-mirror");
            bool onePerView = true;
            for (unsigned sample = 0; sample < 12; ++sample) {
                const auto frame = 60u * (sample + 1);
                onePerView &= tour::PlacementMeshSample(frame, 0, 1) == sample;
                for (unsigned view = 0; view < 4; ++view)
                    onePerView &= tour::PlacementMeshSample(frame, view, 4) ==
                                  (sample % 4 == view ? sample / 4 : UINT64_MAX);
            }
            Check(onePerView, "gpu.canopy-query-rotates-cascades-then-layers");
            tour::StaticGeometry meshGeometry;
            meshGeometry.worldMeshMap = {0};
            meshGeometry.meshes.push_back({1, 33});
            meshGeometry.clusters.resize(34);
            meshGeometry.indexedRanges.push_back({0, lods[0].indexCount, 0});
            meshGeometry.meshMaxVertexIndex.push_back(uint32_t(lods[0].vertexOffset) + 3);
            tour::PlacementMeshRange window{};
            smvk::MeshShaderLimits limits{{2, 128, 1}, 256};
            const auto admitted = [&](uint32_t count) {
                return tour::ResolvePlacementMeshRange(
                    meshGeometry, {0, 4, {}, 33}, lods[0], {}, limits, count, window);
            };
            Check(admitted(128) && window.first == 1 && window.count == 33 && !admitted(129),
                  "gpu.canopy-mesh-dispatch-limits");
            Check(!tour::ResolvePlacementMeshRange(
                      meshGeometry, {0, 4, {}, 32}, lods[0], {}, limits, 128, window),
                  "gpu.canopy-mesh-stale-registration");
            limits.maxTaskWorkGroupTotalCount = 255;
            Check(!admitted(128), "gpu.canopy-mesh-total-limit");
            meshGeometry.worldMeshMap[0] = UINT32_MAX;
            Check(!admitted(1), "gpu.canopy-mesh-no-registration");
            meshGeometry.worldMeshMap[0] = 0;
            meshGeometry.indexedRanges[0].indexCount += 3;
            Check(!admitted(1), "gpu.canopy-mesh-incomplete-topology");

            meshGeometry.meshes[0] = {1, 1};
            meshGeometry.indexedRanges[0].indexCount = 6;
            auto& card = meshGeometry.clusters[1];
            card.vertexCount = 4;
            card.triCount = 2;
            auto cardSeed = lods[0];
            cardSeed.indexCount = 6;
            uint32_t cardId = UINT32_MAX;
            auto fitted = [&](uint32_t capacity, uint32_t clusters = 1u) {
                return tour::ResolvePlacementCardCluster(
                    meshGeometry, {0, 4, {}, clusters}, cardSeed, limits, capacity, cardId);
            };
            Check(fitted(64) && cardId == 1 && !fitted(65) && !fitted(1, 2),
                  "gpu.card-task-block-and-registration-limits");
            card.vertexCount = 0;
            Check(!fitted(1), "gpu.card-task-empty-vertices");
            card.vertexCount = 65;
            Check(!fitted(1), "gpu.card-task-oversize");
            card.vertexCount = 4;
            card.triCount = 1;
            Check(!fitted(1), "gpu.card-task-incomplete-strip");

            tour::PlacementDrawPrograms testPrograms;
            const auto writeMask = testPrograms.OpaqueDepth();
            const auto shadeVisible = testPrograms.PrepassedDepth();
            Check(writeMask.depthTestEnable && writeMask.writeEnable &&
                      writeMask.depthFunc == smvk::CompareOp::GreaterEqual &&
                      shadeVisible.depthTestEnable && !shadeVisible.writeEnable &&
                      shadeVisible.depthFunc == smvk::CompareOp::Equal,
                  "gpu.canopy-coverage-depth-state");
            testPrograms.gbuffer.shaderCount = 2;
            Check(!testPrograms.SeparateCoverage(true, true), "gpu.canopy-needs-cutout");
            testPrograms.cutoutDepth.shaderCount = 2;
            Check(testPrograms.SeparateCoverage(true, true) &&
                      !testPrograms.SeparateCoverage(false, true) &&
                      !testPrograms.SeparateCoverage(true, false),
                  "gpu.canopy-coverage-only-for-batched-receivers");
            testPrograms.gbuffer.shaderCount = 0;
            Check(!testPrograms.SeparateCoverage(true, true), "gpu.canopy-needs-receiver");
            testPrograms.cutoutDepth.shaderCount = 0;
            for (uint32_t bin = 0; bin < 6; ++bin)
                rt->meshTable.ranges[bin] = {100u * bin,
                                             65u + bin,
                                             lods[bin].indexCount,
                                             lods[bin].indexCount,
                                             lods[bin].indexCount,
                                             {32u + bin, 32u + bin, 32u + bin}};
            // Bin 1 has a permanent triangle and a sheltered snow triangle.
            // Check the packed command itself, including a nonzero cluster base.
            auto& winter = rt->meshTable.ranges[1];
            winter.permanent = 3;
            winter.meshletEnds = {33, 34, 34};
            rt->meshPrograms = &testPrograms;
            Check(checkBatch(0, eye, false), "gpu.canopy-task-stream-near");
            auto checkPrefix = [&]() {
                const auto& camera = rt->cameraBatches.at(0);
                uint32_t count = 0;
                if (!rm.DownloadDataFromBuffer(camera.packed, &count, sizeof(count)) || !count ||
                    count > tour::kPlacementCrownBins * rt->slotBudget)
                    return false;
                std::vector<tour::PlacementTaskCommand> commands(count);
                if (!rm.DownloadDataFromBuffer(camera.packed,
                                               commands.data(),
                                               count * sizeof(commands[0]),
                                               camera.TaskOffset(rt->slotBudget)))
                    return false;
                for (const auto& command : commands)
                    if (command.firstCluster == winter.first)
                        return command.count == 34 &&
                               command.tierAndPermanent == ((33u << 2u) | 1u);
                return false;
            };
            Check(checkPrefix(), "gpu.canopy-task-snow-preserves-permanent-prefix");
            Check(checkBatch(0, eye + glm::vec3(1000, 0, 0), true), "gpu.canopy-batch-far");
            rt->meshTable.cardCount = 3;
            for (uint32_t i = 0; i < 3; ++i)
                rt->meshTable.cardClusters[i] = 123u + 17u * i;
            Check(rt->MeshCards() && checkBatch(0, eye + glm::vec3(1000, 0, 0), true),
                  "gpu.card-task-stream-camera-cascades-mirror");
            Check(checkBatch(1, eye, false), "gpu.canopy-batch-empty-rewrites-count");
            rt->meshTable.cardCount = 0;
            Check(!rt->MeshCards() && checkBatch(0, eye + glm::vec3(1000, 0, 0), true),
                  "gpu.card-indexed-fallback-with-solid-tasks");

            // Auxiliary culling reuses the swept receiver planes only for the
            // specified cascade. Close slice 0, keep a populated mirror and
            // then reuse the same flight without planes to detect stale rejects.
            std::array<tour::gpu_scene::HierarchyReceiverHull, 4> receivers{};
            receivers[0].planes[0] = {1.f, 0.f, 0.f, -1.e6f};
            receivers[0].count = 1;
            host.RunFrame([&](smvk::RenderGraph& g) {
                Check(rt->RecordAuxiliaryCulls(rm,
                                               g,
                                               0,
                                               drawSlabL,
                                               rm.GetBufferDeviceAddress(drawSlab),
                                               2,
                                               4,
                                               eye,
                                               0,
                                               0,
                                               {},
                                               0,
                                               0,
                                               {},
                                               receivers),
                      "gpu.canopy-receiver-record");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            const auto& clipped = rt->shadowBatches.at(0);
            uint32_t rejected[2]{}, mirror[2]{};
            Check(rm.DownloadDataFromBuffer(clipped.packed, rejected, sizeof(rejected)) &&
                      rm.DownloadDataFromBuffer(
                          clipped.packed, mirror, sizeof(mirror), 4 * clipped.viewStride) &&
                      !rejected[0] && !rejected[1] && mirror[0] && !mirror[1],
                  "gpu.canopy-receiver-keeps-reflection");
            Check(checkBatch(0, eye, false), "gpu.canopy-receiver-reset");
            rt->meshPrograms = nullptr;
            Check(checkBatch(0, eye, false) && !rt->cameraBatches.at(0).meshAddress,
                  "gpu.canopy-task-stream-fallback");

            // The previous auxiliary table has a populated mirror. This
            // time the CPU rejects only that slice. Its stale raw commands
            // must not be packed again, even though the row is still live.
            smvk::RenderViewSet broad;
            const auto open =
                broad.AllocateView(viewProj, {512, 512}, smvk::RenderViewFlagBit_Custom);
            for (int i = 1; i < 4; ++i)
                broad.AllocateView(viewProj, {512, 512}, smvk::RenderViewFlagBit_Custom);
            glm::mat4 outside(1.f);
            outside[3].x = 10000.f;
            const auto shut =
                broad.AllocateView(outside, {512, 512}, smvk::RenderViewFlagBit_Custom);
            rt->PlanCanopyViews(broad, open, open, 4, shut);
            host.RunFrame([&](smvk::RenderGraph& g) {
                Check(rt->RecordAuxiliaryCulls(
                          rm, g, 0, drawSlabL, rm.GetBufferDeviceAddress(drawSlab), 2, 4, eye, 0),
                      "gpu.canopy-partial-aux");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            const auto& partial = rt->shadowBatches.at(0);
            rt->CheckPackedDraws(rm, partial, 1, true);
            uint32_t first[2]{}, second[2]{};
            Check(partial.tiles.size() == 2 && partial.work.size() == rt->BatchRows + 8 &&
                      rm.DownloadDataFromBuffer(partial.packed, first, sizeof(first)) &&
                      rm.DownloadDataFromBuffer(
                          partial.packed, second, sizeof(second), 4 * partial.viewStride) &&
                      first[0] && !second[0] && !second[1],
                  "gpu.canopy-cpu-skips-mirror");
            Check(partial.tiles.size() == 2 &&
                      partial.tiles[1].visible - partial.tiles[0].visible ==
                          4 * rt->VisibleStride() * sizeof(uint32_t),
                  "gpu.canopy-sparse-visibility-stride");
            Check(rt->pass.instanceBuffers.size() == 1 && rt->pass.countBuffers.size() == 1 &&
                      rt->pass.TileCountAddress(rm, 1) - rt->pass.TileCountAddress(rm, 0) ==
                          sizeof(tour::PlacementCountGpu) &&
                      rt->pass.TileInstancesAddress(rm, 1) - rt->pass.TileInstancesAddress(rm, 0) ==
                          sizeof(tour::RenderInstance) * rt->maxInstancesPerTile,
                  "gpu.canopy-shared-page-offsets");
            // Leave a hole between an active sun view and the mirror.
            // Their commands keep their view IDs, but the second surviving
            // slice must follow the first immediately in the index buffer.
            for (auto& tile : rt->active)
                tile.viewMask = (1u << 1) | (1u << 5);
            host.RunFrame([&](smvk::RenderGraph& g) {
                Check(rt->RecordAuxiliaryCulls(
                          rm, g, 0, drawSlabL, rm.GetBufferDeviceAddress(drawSlab), 2, 4, eye, 0),
                      "gpu.canopy-sparse-interior");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            const auto& sparse = rt->shadowBatches.at(0);
            rt->CheckPackedDraws(rm, sparse, 1, true);
            Check(sparse.tiles.size() == 2 && sparse.VisibleSlice(0, 4) == 1 &&
                      sparse.tiles[1].visible - sparse.tiles[0].visible ==
                          2 * rt->VisibleStride() * sizeof(uint32_t) &&
                      rm.DownloadDataFromBuffer(
                          sparse.packed, first, sizeof(first), sparse.viewStride) &&
                      rm.DownloadDataFromBuffer(
                          sparse.packed, second, sizeof(second), 4 * sparse.viewStride) &&
                      !first[0] && !first[1] && second[0],
                  "gpu.canopy-mirror-after-skipped-cascades");
            rt->PlanCanopyViews(broad, shut, 0, 0, UINT32_MAX);
            host.RunFrame([&](smvk::RenderGraph& g) {
                rt->RecordCullChain(rm,
                                    g,
                                    0,
                                    drawSlabL,
                                    rm.GetBufferDeviceAddress(drawSlab),
                                    1,
                                    eye,
                                    tour::kPlacementCullFrustum);
            });
            Check(rt->cameraBatches.at(0).tiles.empty(), "gpu.canopy-cpu-empty-camera");
            for (auto& tile : rt->active)
                tile.viewMask = UINT32_MAX;

            // One projected pixel per world meter, independently of position.
            // Compare the size gate with the actual scattered instance scales.
            smvk::RenderView testView{};
            testView.m_viewProjectionMatrix = glm::mat4(1.f / 256.f);
            testView.m_viewProjectionMatrix[3] = {0, 0, .5f, 1};
            testView.m_renderTargetSize = {512, 512, 1.f / 512.f, 1.f / 512.f};
            testView.m_renderViewFlags = smvk::RenderViewFlagBit_MainView;
            auto vp = rm.CreateBuffer(sizeof(testView), smvk::BufferType_Storage, "tile camera");
            auto pyramid = rm.CreateBuffer(sizeof(float), smvk::BufferType_Storage, "tile ridge");
            auto vpL = rg.AddExternalBuffer(vp, "tile camera");
            auto pyramidL = rg.AddExternalBuffer(pyramid, "tile ridge");
            uint32_t liveCount = 0, tallCount = 0;
            for (auto& range : rt->prototypeY)
                range = {-.125f, .125f};
            for (size_t i = 0; i < rt->active.size(); ++i) {
                if (!rt->active[i].published)
                    continue;
                std::vector<tour::RenderInstance> trees;
                liveCount += rt->pass.DownloadTile(rm, uint32_t(i), trees, rt->maxInstancesPerTile);
                for (const auto& tree : trees)
                    tallCount += .25f * tree.scale.x >= .45f;
            }
            Check(tallCount && tallCount < liveCount, "gpu.canopy-height-straddles-threshold");
            auto hullProbe = [&](float z, float threshold, uint32_t verdict, uint32_t expected) {
                rt->minHeightPixels = threshold;
                rm.UploadDataToBuffer(vp,
                                      &testView,
                                      sizeof(testView),
                                      smvk::PipelineStageBit_Compute,
                                      smvk::AccessFlags::ShaderRead);
                rm.UploadDataToBuffer(pyramid,
                                      &z,
                                      sizeof(z),
                                      smvk::PipelineStageBit_Compute,
                                      smvk::AccessFlags::ShaderRead);
                host.RunFrame([&](smvk::RenderGraph& g) {
                    rt->RecordCullChain(rm,
                                        g,
                                        0,
                                        vpL,
                                        rm.GetBufferDeviceAddress(vp),
                                        0,
                                        eye,
                                        tour::kPlacementCullFrustum,
                                        pyramidL,
                                        rm.GetBufferDeviceAddress(pyramid),
                                        tour::PlacementHizInfo(1, 1, 1),
                                        60);
                });
                rm.FlushUploads();
                rm.WaitForUploads();
                const auto& camera = rt->cameraBatches[0];
                glm::uvec4 results[2]{};
                tour::PlacementIndirectCmd commands[2 * tour::PlacementWorldRuntime::BatchBins]{};
                if (!rm.DownloadDataFromBuffer(
                        camera.raw, results, sizeof(results), camera.verdictOffset) ||
                    !rm.DownloadDataFromBuffer(camera.raw, commands, sizeof(commands)))
                    return false;
                uint32_t drawn = 0;
                for (unsigned i = 0; i < 2; ++i) {
                    if (results[i].x != verdict)
                        return false;
                    for (unsigned j = 0; j < 9; ++j)
                        drawn += commands[i * rt->BatchBins + j].instanceCount;
                }
                return drawn == expected;
            };
            Check(hullProbe(0.f, 0.f, 0, liveCount), "gpu.canopy-hull-sky");
            Check(hullProbe(0.f, .45f, 0, tallCount), "gpu.canopy-projected-height-cutoff");
            Check(hullProbe(.95f, 0.f, 2, 0), "gpu.canopy-hull-behind-ridge");
            // The same ridge hides both reflected tiles. A sun slice using
            // an identical projection must still see both tile populations.
            smvk::RenderView twoViews[2]{testView, testView};
            twoViews[0].m_renderViewFlags = smvk::RenderViewFlagBit_ShadowCascade;
            twoViews[1].m_renderViewFlags = smvk::RenderViewFlagBit_Custom;
            auto pairBuffer =
                rm.CreateBuffer(sizeof(twoViews), smvk::BufferType_Storage, "aux ridge");
            auto pairL = rg.AddExternalBuffer(pairBuffer, "aux ridge");
            rm.UploadDataToBuffer(pairBuffer,
                                  twoViews,
                                  sizeof(twoViews),
                                  smvk::PipelineStageBit_Compute,
                                  smvk::AccessFlags::ShaderRead);
            host.RunFrame([&](smvk::RenderGraph& g) {
                Check(rt->RecordAuxiliaryCulls(rm,
                                               g,
                                               0,
                                               pairL,
                                               rm.GetBufferDeviceAddress(pairBuffer),
                                               0,
                                               1,
                                               eye,
                                               1,
                                               60,
                                               pyramidL,
                                               rm.GetBufferDeviceAddress(pyramid),
                                               tour::PlacementHizInfo(1, 1, 1),
                                               eye),
                      "gpu.canopy-mirror-depth");
            });
            rm.FlushUploads();
            rm.WaitForUploads();
            const auto& ridge = rt->shadowBatches[0];
            rt->CheckPackedDraws(rm, ridge, 60, true);
            Check(rm.DownloadDataFromBuffer(ridge.packed, first, sizeof(first)) &&
                      rm.DownloadDataFromBuffer(
                          ridge.packed, second, sizeof(second), ridge.viewStride) &&
                      first[0] && !second[0] && !second[1],
                  "gpu.canopy-mirror-depth-isolated");
            rg.FreeBuffer(pairL);
            testView.m_viewProjectionMatrix[2].z = 0.f;
            testView.m_viewProjectionMatrix[3].z = 1.f;
            Check(hullProbe(.95f, .45f, 0, liveCount), "gpu.canopy-hull-near-plane-keeps");
            testView.m_viewPlanes[0] = {0, 1, 0, -10000};
            Check(hullProbe(0.f, 0.f, 1, 0), "gpu.canopy-hull-vertical-plane");
            rg.FreeBuffer(vpL);
            rg.FreeBuffer(pyramidL);
        }
        rt->Destroy(rg);
    }

    // =====================================================================
    // Render smoke: bake-authored FULL-quaternion instances uploaded DIRECTLY
    // (no procedural scatter) run the PR03 chain and round-trip the quaternion
    // through the GPU buffers — the ABI + feed entry point for the baked
    // placement runtime.
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: full-quaternion round-trip\n");
    {
        ::tour::PlacementCullPrograms cullProgs;
        ok = cullProgs.Ensure(rm);
        Check(ok && cullProgs.Valid(), "gpu.smoke-programs");
        ::tour::PlacementPass bp;
        ::tour::PlacementPassDesc bd{};
        bd.maxInstancesPerTile = 64;
        bd.maxTiles = 1;
        ok = bp.Ensure(rm, rg, bd);
        Check(ok && bp.Valid(), "gpu.smoke-pass");
        ::tour::PlacementVisibleSet bv;
        ok = bv.Create(rm, rg, 64, true);
        Check(ok && bv.Valid(), "gpu.smoke-visset");

        // Three authored instances: identity, 90deg yaw, and 90deg yaw + a
        // 45deg tilt — a full quaternion with pitch the yaw-only path drops.
        std::vector<::tour::RenderInstance> authored(3);
        authored[0].position = glm::vec3(0, 0, 0);
        authored[0].rotation = glm::vec4(0, 0, 0, 1);
        authored[0].scale = glm::vec3(1);
        authored[0].prototypeId = 0;
        authored[0].stableLow = 9000;
        authored[0].customB = 0;
        authored[1].position = glm::vec3(2, 0, 0);
        authored[1].rotation = ::tour::QuatFromYaw(1.5707963f);
        authored[1].scale = glm::vec3(2);
        authored[1].prototypeId = 0;
        authored[1].stableLow = 9001;
        authored[1].customB = 1;
        glm::quat qy = glm::angleAxis(1.5707963f, glm::vec3(0, 1, 0));
        glm::quat qx = glm::angleAxis(0.7853981f, glm::vec3(1, 0, 0));
        glm::quat q = qx * qy;
        authored[2].position = glm::vec3(4, 0, 0);
        authored[2].rotation = glm::vec4(q.x, q.y, q.z, q.w);
        authored[2].scale = glm::vec3(1.5f);
        authored[2].prototypeId = 0;
        authored[2].stableLow = 9002;
        authored[2].customB = 2;

        // The baked runtime's feed: upload the instances + the count directly.
        bp.ClearTile(rm, 0);
        rm.UploadDataToBuffer(bp.instanceBuffers[0],
                              authored.data(),
                              sizeof(::tour::RenderInstance) * authored.size(),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead,
                              0,
                              0);
        ::tour::PlacementCountGpu cnt{uint32_t(authored.size()), 0, 64, 0};
        rm.UploadDataToBuffer(bp.countBuffers[0],
                              &cnt,
                              sizeof(cnt),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead,
                              0,
                              0);

        // One species, with optional reduced and raster-impostor draw bins.
        ::tour::PlacementProtoRow prows[3] = {};
        prows[0].bounds = glm::vec4(0, 0, 0, 0.5f);
        prows[0].indexCount = 300;
        prows[0].firstIndex = 0;
        prows[0].vertexOffset = 0;
        prows[1] = prows[2] = prows[0];
        prows[1].indexCount = 90;
        prows[2].indexCount = 6;
        prows[0].seasonal = {150, 210, 270, 300};
        prows[1].seasonal = {30, 60, 90, 90};
        smvk::Holder<smvk::BufferHandle> ptab =
            rm.CreateBuffer(sizeof(prows), smvk::BufferType_Storage, "smoke proto table");
        rm.UploadDataToBuffer(ptab,
                              prows,
                              sizeof(prows),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead,
                              0,
                              0);
        const uint64_t ptabBDA = rm.GetBufferDeviceAddress(ptab);

        ::tour::PlacementCullPush cp{};
        cp.instances = bp.TileInstancesAddress(rm, 0);
        cp.count = bp.TileCountAddress(rm, 0);
        cp.mask = bv.MaskAddress(rm);
        cp.bins = bv.BinsAddress(rm);
        cp.alive = 0;
        cp.renderViews = rm.GetBufferDeviceAddress(viewSlab);
        cp.renderViewIndex = 0;
        cp.cullFlags = ::tour::kPlacementCullFrustum;
        cp.protoTable = ptabBDA;
        cp.protoCount = 1;
        cp.camPos = glm::vec3(0, 0, 0);
        cp.maxInstanceScale = 2.0f;

        ::tour::PlacementScatterVisPush sp{};
        sp.instances = bp.TileInstancesAddress(rm, 0);
        sp.count = bp.TileCountAddress(rm, 0);
        sp.mask = bv.MaskAddress(rm);
        sp.bins = bv.BinsAddress(rm);
        sp.visible = bv.VisibleAddress(rm);
        sp.protoCount = 1;

        ::tour::PlacementDrawBuildPush dp{};
        dp.bins = bv.BinsAddress(rm);
        dp.indirect = bv.IndirectAddress(rm);
        dp.protoTable = ptabBDA;
        dp.protoCount = 1;

        auto recordSmoke = [&](smvk::RenderGraph& g) {
            smvk::RenderPass& cull = ::tour::PlacementCullPrograms::AddCullPass(
                g, bp, 0, bv, smvk::LogicalBufferHandle{}, viewSlabL);
            CullFrame& cullFrame = g.PassFrameData<CullFrame>(cull);
            cullFrame.program = &cullProgs.cullProgram;
            cullFrame.push = cp;
            cullFrame.groups = 64;
            cull.SetRecordFn(&RecordCull);
            smvk::RenderPass& pre = ::tour::PlacementCullPrograms::AddPrefixPass(g, bv);
            PrefixFrame& preFrame = g.PassFrameData<PrefixFrame>(pre);
            preFrame.program = &cullProgs.prefixProgram;
            preFrame.push = cp;
            pre.SetRecordFn(&RecordPrefix);
            smvk::RenderPass& sc = ::tour::PlacementCullPrograms::AddScatterVisPass(g, bp, 0, bv);
            ScatterVisFrame& scFrame = g.PassFrameData<ScatterVisFrame>(sc);
            scFrame.program = &cullProgs.scatterProgram;
            scFrame.push = sp;
            scFrame.groups = 64;
            sc.SetRecordFn(&RecordScatterVis);
            smvk::RenderPass& db = ::tour::PlacementCullPrograms::AddDrawBuildPass(g, bv);
            DrawBuildFrame& dbFrame = g.PassFrameData<DrawBuildFrame>(db);
            dbFrame.program = &cullProgs.buildProgram;
            dbFrame.push = dp;
            db.SetRecordFn(&RecordDrawBuild);
        };
        bv.ClearFrame(rm);
        host.RunFrame(recordSmoke);
        rm.FlushUploads();
        rm.WaitForUploads();

        // The quaternion + position + scale must survive the GPU round-trip.
        std::vector<::tour::RenderInstance> readback(3);
        ok = rm.DownloadDataFromBuffer(
            bp.instanceBuffers[0], readback.data(), sizeof(::tour::RenderInstance) * 3);
        Check(ok, "gpu.smoke-instance-readback");
        Check(SortedEqual(authored, readback), "gpu.smoke-quaternion-roundtrip");

        // All three visible -> one bin of 3, the indirect command instanceCount 3.
        ::tour::PlacementBinsGpu binsOut;
        ok = rm.DownloadDataFromBuffer(bv.bins, &binsOut, sizeof(binsOut));
        Check(ok && binsOut.counts[0] == 3 && binsOut.total == 3, "gpu.smoke-bins");
        ::tour::PlacementIndirectCmd cmdOut;
        ok = rm.DownloadDataFromBuffer(bv.indirect, &cmdOut, ::tour::kPlacementIndirectStride);
        Check(ok && cmdOut.instanceCount == 3 && cmdOut.indexCount == 300, "gpu.smoke-indirect");

        // One instance per tier, deliberately in a different order than the
        // source. Verify the count -> scatter join, not just indirect totals.
        authored[0].position.x = 500.f;
        authored[1].position.x = 32.f;
        authored[2].position.x = 170.f;
        rm.UploadDataToBuffer(bp.instanceBuffers[0],
                              authored.data(),
                              sizeof(::tour::RenderInstance) * authored.size(),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead,
                              0,
                              0);
        cp.cullFlags = sp.cullFlags = ::tour::kPlacementCullCanopyLods;
        cp.protoCount = sp.protoCount = dp.protoCount = 3;
        cp.camPos = sp.camPos = glm::vec3(3.f, 2.f, 1.f);
        bv.ClearFrame(rm);
        host.RunFrame(recordSmoke);
        rm.FlushUploads();
        rm.WaitForUploads();
        ::tour::PlacementIndirectCmd draws[3]{};
        uint32_t slots[3]{};
        Check(rm.DownloadDataFromBuffer(bv.indirect, draws, sizeof(draws)) &&
                  rm.DownloadDataFromBuffer(bv.visible, slots, sizeof(slots)) && slots[0] == 1 &&
                  slots[1] == 2 && slots[2] == 0,
              "gpu.canopy-source-slots");
        for (int i = 0; i < 3; ++i)
            Check(draws[i].indexCount == prows[i].indexCount && draws[i].instanceCount == 1 &&
                      draws[i].firstInstance == uint32_t(i),
                  "gpu.canopy-indirect-tiers");

        // Different LODs can need different seasonal prefixes. The
        // contact window follows the main eye even in a reflected view.
        const auto season = [&](float line, float reach, uint32_t full, uint32_t reduced) {
            cp.snowLine = line;
            cp.contactReach = reach;
            cp.contactEye = {32.f, 0.f};
            bv.ClearFrame(rm);
            host.RunFrame(recordSmoke);
            rm.FlushUploads();
            rm.WaitForUploads();
            return rm.DownloadDataFromBuffer(bv.indirect, draws, sizeof(draws)) &&
                   draws[0].indexCount == full && draws[1].indexCount == reduced &&
                   draws[2].indexCount == 6 && draws[0].instanceCount == 1 &&
                   draws[1].instanceCount == 1 && draws[2].instanceCount == 1;
        };
        Check(season(100.f, 25.f, 300, 90), "gpu.canopy-winter-contact");
        Check(season(100.f, 0.f, 270, 90), "gpu.canopy-winter-no-contact");
        Check(season(570.f, 0.f, 210, 60), "gpu.canopy-sheltered-pockets");
        Check(season(0.f, 25.f, 150, 30), "gpu.canopy-snow-disabled");
        Check(season(1650.f, 25.f, 150, 30), "gpu.canopy-dry-forest");

        // Stable key 9000 changes at 209.5..245.5 m. The two adjacent draws
        // get complementary coverage but read the same persistent slot.
        cp.camPos = sp.camPos = glm::vec3(279.f, 0.f, 0.f);
        bv.ClearFrame(rm);
        host.RunFrame(recordSmoke);
        rm.FlushUploads();
        rm.WaitForUploads();
        uint32_t faded[4]{};
        Check(rm.DownloadDataFromBuffer(bv.indirect, draws, sizeof(draws)) &&
                  rm.DownloadDataFromBuffer(bv.visible, faded, sizeof(faded)) &&
                  draws[1].instanceCount == 3 && draws[2].instanceCount == 1 &&
                  draws[1].indexCount == 30 && draws[2].indexCount == 6 &&
                  (faded[3] & 65535u) == 0 && (faded[3] & 0x1000000u) && (faded[3] & 0xff0000u) &&
                  std::find(faded, faded + 3, faded[3] ^ 0x1000000u) != faded + 3,
              "gpu.canopy-transition-pair");
    }

    // =====================================================================
    // Baked placement runtime: bucketed authored points + TILE-LOCAL proto
    // palettes drive the PR03 chain per tile (the Phase-3 feed for the
    // PointInstancer cloud — no procedural scatter, no constraint).
    // =====================================================================
    std::fprintf(stderr, "[place-gpu] stage: baked placement runtime\n");
    {
        // Two GLOBAL render prototypes; points in two tiles, each referencing
        // a DIFFERENT subset so the per-tile palettes differ (the whole point
        // of the tile-local palette).
        ::tour::BakedPlacementAsset asset;
        ::tour::BakedRenderPrototype rp0, rp1;
        rp0.meshKey = 0;
        rp0.surfaceIndex = 0;
        rp1.meshKey = 1;
        rp1.surfaceIndex = 0;
        asset.renderPrototypes = {rp0, rp1};
        const auto add = [&](glm::vec3 p, uint32_t proto, uint32_t lo) {
            ::tour::BakedPlacementPoint pt;
            pt.position = p;
            pt.rotation[0] = pt.rotation[1] = pt.rotation[2] = 0.0f;
            pt.rotation[3] = 1.0f;
            pt.scale = glm::vec3(1.0f);
            pt.renderPrototypeId = proto;
            pt.stableId.w[0] = lo;
            pt.flags = 0;
            asset.points.push_back(pt);
        };
        add({0, 0, 0}, 0, 1);  // tile (0,0) proto 0
        add({1, 0, 0}, 0, 2);  // tile (0,0) proto 0
        add({2, 0, 0}, 1, 3);  // tile (0,0) proto 1
        add({20, 0, 0}, 1, 4); // tile (1,0) proto 1 (tileSize 16)

        std::vector<::tour::BakedPlacementTile> tiles = ::tour::BucketBakedPlacement(asset, 16.0f);
        Check(tiles.size() == 2, "gpu.baked-tiles");

        // Resolved geometry: proto 0 -> 300 idx @ firstIndex 0; proto 1 ->
        // 300 idx @ firstIndex 64 (distinct index ranges to prove the local
        // palette resolves the RIGHT global proto's range per tile).
        std::vector<::tour::BakedProtoGeometry> geo(2);
        geo[0].boundsMin = glm::vec3(-1, -1, -1);
        geo[0].boundsMax = glm::vec3(1, 1, 1);
        geo[0].indexCount = 300;
        geo[0].firstIndex = 0;
        geo[1].boundsMin = glm::vec3(-1, -1, -1);
        geo[1].boundsMax = glm::vec3(1, 1, 1);
        geo[1].indexCount = 300;
        geo[1].firstIndex = 64;

        ::tour::BakedPlacementRuntime brt;
        brt.tiles = &tiles;
        brt.protoGeometry = &geo;
        brt.tileSize = 16.0f;
        brt.slotBudget = 2;
        brt.viewBudget = 1;
        brt.maxInstancesPerTile = 64;
        Check(brt.Create(rm, rg) && brt.Valid(), "gpu.baked-create");

        const glm::vec4 interest[1] = {glm::vec4(-8.0f, -8.0f, 32.0f, 32.0f)};
        host.RunFrame([&](smvk::RenderGraph& g) {
            brt.BeginFrame(rm, g, interest, 1);
            brt.RecordCullChain(rm,
                                g,
                                0,
                                viewSlabL,
                                rm.GetBufferDeviceAddress(viewSlab),
                                0,
                                glm::vec3(0, 5, 0),
                                ::tour::kPlacementCullFrustum);
        });
        rm.FlushUploads();
        rm.WaitForUploads();

        int32_t slotT0 = -1, slotT1 = -1;
        for (size_t s = 0; s < brt.active.size(); ++s) {
            if (!brt.active[s].published)
                continue;
            if (brt.active[s].key == ::tour::TileID{0, 0, 0})
                slotT0 = int32_t(s);
            if (brt.active[s].key == ::tour::TileID{1, 0, 0})
                slotT1 = int32_t(s);
        }
        Check(slotT0 >= 0 && slotT1 >= 0, "gpu.baked-two-published");
        Check(brt.TileProtoCount(slotT0) == 2 && brt.TileProtoCount(slotT1) == 1,
              "gpu.baked-local-proto-counts");

        if (slotT0 >= 0) {
            const ::tour::PlacementVisibleSet* vs = brt.VisSet(slotT0);
            Check(vs != nullptr, "gpu.baked-visset-t0");
            ::tour::PlacementBinsGpu binsOut;
            ok = rm.DownloadDataFromBuffer(vs->bins, &binsOut, sizeof(binsOut));
            Check(ok && binsOut.counts[0] == 2 && binsOut.counts[1] == 1 && binsOut.total == 3,
                  "gpu.baked-t0-bins");
            ::tour::PlacementIndirectCmd cmds[2];
            ok =
                rm.DownloadDataFromBuffer(vs->indirect, cmds, ::tour::kPlacementIndirectStride * 2);
            Check(ok && cmds[0].instanceCount == 2 && cmds[0].indexCount == 300 &&
                      cmds[0].firstIndex == 0 && cmds[1].instanceCount == 1 &&
                      cmds[1].indexCount == 300 && cmds[1].firstIndex == 64,
                  "gpu.baked-t0-indirect");
        }
        if (slotT1 >= 0) {
            const ::tour::PlacementVisibleSet* vs = brt.VisSet(slotT1);
            Check(vs != nullptr, "gpu.baked-visset-t1");
            ::tour::PlacementBinsGpu binsOut;
            ok = rm.DownloadDataFromBuffer(vs->bins, &binsOut, sizeof(binsOut));
            Check(ok && binsOut.counts[0] == 1 && binsOut.total == 1, "gpu.baked-t1-bins");
            ::tour::PlacementIndirectCmd cmd;
            ok = rm.DownloadDataFromBuffer(vs->indirect, &cmd, ::tour::kPlacementIndirectStride);
            // Tile (1,0)'s LOCAL proto 0 is GLOBAL proto 1 -> firstIndex 64
            // (the palette resolves the correct global index range per tile).
            Check(ok && cmd.instanceCount == 1 && cmd.indexCount == 300 && cmd.firstIndex == 64,
                  "gpu.baked-t1-indirect-local-palette");
        }
        brt.Destroy(rg);
    }

    std::printf("[place-gpu] done: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
