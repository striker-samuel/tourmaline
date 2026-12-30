// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// App-side frame context: engine FrameContext plus the per-frame addresses
// and handles frame renderers need (filled by main per frame, read by
// IFrameRenderer::AppendPasses implementations).

#include <Engine/App/world.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Rendergraph/renderer.h>

#include <glm/glm.hpp>

#include <functional>

namespace tour {

struct AppFrameContext : public smvk::FrameContext {
    // Full scene push (value-copied into recording lambdas). Owned by
    // the renderer interface — see IRenderer::PushConstants.
    IRenderer::PushConstants pc{};
    // Forward+:
    smvk::LogicalImageViewHandle depthView{}; // 1x prepass depth target
    smvk::ImageViewHandle depthViewHandle{};  // physical view (bindless)
    // Option A occluder depth: HZB source (big solid occluders, crudest
    // LOD). Empty handles = legacy path (HZB over depthView above).
    smvk::LogicalImageViewHandle hizDepthView{};
    smvk::ImageViewHandle hizDepthViewHandle{};
    uint32_t hizDepthBindless = UINT32_MAX;
    smvk::LogicalBufferHandle fpLights{}; // per-frame light buffer
    uint32_t fpLightCount = 0;
    // Hierarchical phase-1 artifacts for the forward+ tile cull (FFXVI
    // tiled/zBin masks; see forwardplus.h). Set as ONE group by the
    // WorldRenderer: fpMaskLightCount > 0 iff the zBin + tile-mask flight
    // slices were uploaded this frame AND both addresses are valid. All
    // zero (the common case under deferred shadows, or TOURMALINE_FP_MASKS
    // =0, or a resize-frame race) -> the cull's linear fallback.
    uint64_t fpZBins = 0;
    uint64_t fpTileMasks = 0;
    uint32_t fpMaskLightCount = 0;
    uint32_t fpMaskGroupCountX = 0;
    // Decal ring (per-frame ForwardPlusDecal upload; hints ride the tile
    // cull + Main passes like fpLights).
    smvk::LogicalBufferHandle decals{};
    uint32_t decalCount = 0;
    // Terrain, an opaque seed or the CPU prepass wrote the 1x depth. Load depth
    // without assuming that either G-buffer attachment has been initialized.
    bool seedDepthPrimed = false;
    // Canonical GPU raster owner for Main and prepass only. Empty when the
    // opt-in GPU raster did not prepare this flight. A skinned source remains
    // on the existing GPU-skinned legacy path.
    std::function<bool(::tour::NodeId)> gpuRasterOwnsNode{};
    // GPU raster depth (and optional thin G-buffer) has already been
    // appended and cleared the targets; complementary legacy prepass Loads.
    bool gpuSceneDepthPrimed = false;
    // The terrain pair can be live before the first mesh draw. This must
    // never claim GPU Scene depth ownership or suppress its mesh prepass.
    bool terrainGbufferPrimed = false;
    // Only producers of the current frame's primary depth may set these
    // bits. The isolated Hi-Z occluder target never primes Main.
    [[nodiscard]] smvk::AttachmentLoadOp DepthLoad() const {
        return seedDepthPrimed || gpuSceneDepthPrimed ? smvk::AttachmentLoadOp::Load
                                                      : smvk::AttachmentLoadOp::Clear;
    }
    // A terrain or visibility seed can require Load without covering every
    // opaque draw. Only a complete 1x prepass permits read-only scene depth.
    [[nodiscard]] bool MainWritesOpaqueDepth(bool msaa, bool scenePrepass) const {
        return msaa || !scenePrepass || DepthLoad() == smvk::AttachmentLoadOp::Clear;
    }
    [[nodiscard]] bool GbufferPrimed() const {
        return terrainGbufferPrimed || gpuSceneDepthPrimed;
    }
    // Optional per-flight producer of synthetic instance rows for the depth pass.
    smvk::LogicalBufferHandle gpuSceneExpandedInstances{};
    // Error-driven LOD (see Engine/Asset/mesh_optimizer.h): selection
    // inputs shared by every consumer this frame (prepass, main, gfx
    // filter). World::LodIndexForNode keys its halfrate parity cache on
    // lodInputs.frameId; all passes therefore observe identical per-node
    // decisions within a frame.
    bool lodEnabled = false;
    tour::LodFrameInputs lodInputs{};
    // Shader LODs: the Main pass draws instances whose selected level
    // shades vertex-lit (see World::UseVertexLitShaderAt) with the cheap
    // program (direct leg); the gfx filter excludes them from the
    // indirect ranges accordingly (see GfxRenderer::FilterMainView).
    // Mirrors WorldRenderer::ShaderLodActive() — both sides must agree
    // per frame.
    bool lodShaderEnabled = false;
    // The depth prepass intentionally ignores it: transparent is always
    // excluded from depth so SSAO/HZB/tile-cull see opaque only.
    // (Main + MotionVectors branch on the mode directly today; kept here
    // for frame renderers that need it without reaching into WorldRenderer.)
    // SSSR-style thin G-buffer (oct normal + roughness + metal, RGBA8 —
    // see gbuffer.frag.hlsl): written by the Forward+ depth prepass when
    // set (the prepass already rasterizes every opaque surface, so the
    // G-buffer costs a trivial FS + 4 bytes/px on a pass that exists;
    // Main stays untouched). gbufferView: the attachment (empty = the
    // legacy VS-only prepass, no color). The PREPASS binds the
    // gbuffer/gbuffer_masked programs instead of the VS-only
    // depth/shadow pair for the phases. False under MSAA (the prepass
    // depth has no stable 1x companion) and when ALL consumers are off:
    // the SSR trace (receiver normals), the SSGI AO compose's joint
    // bilateral (center normal), and the diffuse SSGI chain (receiver
    // normals + metal + the gbuffer2 albedo layer — see
    // ssgi_diffuse.h) — ANY being on wants it.
    bool ssrGbufferWanted = false;
    smvk::LogicalImageViewHandle gbufferView{};
    // The F0-CHROMA layer 2 (gbuffer.frag.hlsl's SV_Target1: RGB = the
    // metal F0 tint (baseColorFactor x texel), A = materialId/255 — the
    // RGBA8 route of the material-id discussion): rides the SAME
    // ssrGbufferWanted gate (the layer is only meaningful where the
    // G-buffer writer pair binds). Empty = not attached (the trace's
    // flat-F0 fallback). Filled by the WorldRenderer beside gbufferView.
    smvk::LogicalImageViewHandle gbuffer2View{};
    // Northlight depth split (filter on + seed primed depth): when set,
    // the prepass runs FALLBACK-ONLY — items whose selected LOD the gfx
    // filter owns are skipped, because the filter's temporal depth set
    // covers them: the seed pass draws their prev∩curr clusters and the
    // remainder pass the newly visible curr−prev ones (each cluster
    // depthed exactly once, masked with the real alpha test).
    // Resolver: (node, worldMesh, lodIdx, material) -> the filter owns
    // this item's depth (registered gfx mesh, not a shader-LOD
    // vertex-lit level — those draw direct and keep their prepass
    // depth). The material rides along because the far-level shading
    // program is per-material data (see ShaderLodPolicy).
    // Cleared (null) for full-prepass frames.
    std::function<bool(::tour::NodeId, uint32_t, uint32_t, uint32_t)> gfxLodFilterable{};
    // Direct-path skin tail (default.vert.hlsl's 208..240 overlay): the
    // frame's deformed heap (0 = no skinned cluster this frame). The
    // Forward+ prepass and the occluder prepass push it per skinned draw
    // so the direct VS fetches the ANIMATED pose instead of the bind
    // pose (the full-prepass frames the seed/remainder split cannot own).
    uint64_t skinDeformedBda = 0;
    uint32_t skinDeformedBase = 0xFFFFFFFFu;
    bool skinDeformedValid = false;
};

} // namespace tour
