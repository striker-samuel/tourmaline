// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Included inside WorldRenderer's frame construction, after GPUScene Main
// work publication and before directional shadow RenderGraph passes.
//
// Each cascade gets independent GPUScene visibility, work and draw commands.
// Main-view visibility cannot represent light-space/off-camera casters.
// GpuCascadeSubmission is a nested WorldRenderer type (hoisted to the header);
// RecordGpuCascade / HintGpuCascade are WorldRenderer member/static helpers.
std::array<WorldRenderer::GpuCascadeSubmission, smvk::kMaxCascades> gpuCascades{};

// The skinning pass publishes one deformed span per view. Reuse its
// current parity for every cascade, including fused submissions. Other
// pages must never address this page's heap with their global vertex IDs.
uint32_t cascadeSkinCount = 0;
if (fc.skinDeformedValid) {
    for (const auto& page : m_world->pages) {
        if (page && page->hasSkeleton &&
            page->GetSkinnedDeformedVertexBase() == fc.skinDeformedBase) {
            cascadeSkinCount = uint32_t(page->GetSkinnedDeformedSpanBytes() / (5 * sizeof(uint32_t)));
            break;
        }
    }
}
const auto attachCascadePose = [&](tour::gpu_scene::RasterVsPush& vs) {
    if (cascadeSkinCount) {
        vs.skinDeformed = fc.skinDeformedBda;
        vs.skinDeformedBase = fc.skinDeformedBase;
        vs.skinValid = (cascadeSkinCount << 1u) | 1u;
    }
};

static const bool s_gpuSceneShadows = [] {
    const char* e = std::getenv("TOURMALINE_GPU_SCENE_SHADOWS");
    return !e || std::strcmp(e, "0") != 0;
}();
// Experimental CPU/GPU work split and shadow-texel LOD. Defaults keep
// the existing path until raster parity and GPU measurements are available.
static const bool s_shadowTexelLod = [] {
    const char* e = std::getenv("TOURMALINE_SHADOW_TEXEL_LOD");
    return e && std::strcmp(e, "1") == 0;
}();
const auto shadowTexelsPerWorldUnit = [&](const tour::gpu_scene::GpuSceneRenderView& view,
                                          uint32_t cascadeIndex) {
    const auto extent = m_viewportResources.directionalShadows.tileExtent;
    // Default: the cascade builder's precomputed texel density (cheap).
    // TOURMALINE_SHADOW_TEXEL_LOD=1: the projection-matrix-derived spectral
    // bound, conservative under shear/non-orthogonality (the experimental
    // alternative in this PR). Both feed lodProjection.w (ortho metric).
    return s_shadowTexelLod ?
        tour::gpu_scene::OrthographicTexelsPerWorldUnit(
            view.raster.relativeViewProjection, extent.width, extent.height)
        : m_cascadeTexelDensity[cascadeIndex];
};
const auto shadowMinCasterRadius = [&](const tour::gpu_scene::GpuSceneRenderView& view) {
    const auto extent = m_viewportResources.directionalShadows.tileExtent;
    return tour::gpu_scene::ShadowMinCasterRadius(view.raster.relativeViewProjection,
                                                  extent.width, extent.height,
                                                  m_headlessPins.shadowMinCasterTexels);
};
// Swept-volume HZB occlusion for shadow casters (default OFF; =1 to enable).
// Uses the PREVIOUS frame's main-view pyramid (the current frame's is built
// after the shadow passes), so it is one frame stale — see the block below.
// Measured to cull nothing on the flat grid and bistro: the cascade frustum
// already removes casters whose shadows are occluded, so this is opt-in.
static const bool s_shadowHzb = [] {
    const char* e = std::getenv("TOURMALINE_SHADOW_HZB");
    return e && std::strcmp(e, "1") == 0;
}();
const bool canDrawCascades = s_gpuSceneShadows && m_gpuSceneRasterEnabled &&
                             m_gpuSceneDatabaseReady && m_passes.directionalShadows && m_world &&
                             cascadeViewBase != smvk::RenderViewSet::kInvalidIndex;
if (canDrawCascades) {
    // The same shader module is the VS of both shadow PSOs.
    if (m_gpuSceneShadowDepthProgram.shaderCount != 1 ||
        m_gpuSceneShadowMaskedProgram.shaderCount != 2) {
        try {
            if (m_gpuSceneShadowVsModule.empty())
                m_gpuSceneShadowVsModule = m_context->CreateShaderModule(
                    tour::Read("content/shaders/gpu_scene_shadow.vert.hlsl.spv"),
                    "gpuSceneShadowVS");
            if (m_gpuSceneShadowFsModule.empty())
                m_gpuSceneShadowFsModule = m_context->CreateShaderModule(
                    tour::Read("content/shaders/gpu_scene_shadow.frag.hlsl.spv"),
                    "gpuSceneShadowMaskedFS");
            if (!m_gpuSceneShadowVsModule.empty() && !m_gpuSceneShadowFsModule.empty()) {
                smvk::Shader vs{.module = m_gpuSceneShadowVsModule,
                                .entryPoint = "mainVS", .stage = smvk::ShaderStage::Vertex};
                smvk::Shader fs{.module = m_gpuSceneShadowFsModule,
                                .entryPoint = "mainPS", .stage = smvk::ShaderStage::Fragment};
                m_gpuSceneShadowDepthProgram = {.shaders = {vs}, .shaderCount = 1};
                m_gpuSceneShadowMaskedProgram = {.shaders = {vs, fs}, .shaderCount = 2};
            }
        } catch (...) {
            // The full direct caster path remains authoritative when modules
            // are not compiled or cannot be loaded. Never drop ownership.
        }
    }
}
const bool shadowProgramsReady = canDrawCascades && m_gpuSceneShadowDepthProgram.shaderCount == 1 &&
                                 m_gpuSceneShadowMaskedProgram.shaderCount == 2;
static const bool s_cacheCascadeDepth = [] {
    const char* e = std::getenv("TOURMALINE_SHADOW_CACHE");
    return !e || std::strcmp(e, "0") != 0;
}();
static const bool interleaveRequested =
    tour::shadow_work::Enabled(std::getenv("TOURMALINE_SHADOW_INTERLEAVE"));
// Vertex wind moves casters independently of the transform revision.
const bool cacheableCascades = s_cacheCascadeDepth && shadowProgramsReady &&
    !m_gpuSceneSync.HasVegetation() &&
    !fusedActive && !m_hierarchyRenderActive && !placementCount && !fc.skinDeformedValid &&
    !s_shadowHzb && !EvsmActive() && !interleaveRequested && !m_gpuSceneRasterLegacyCount &&
    !m_gpuSceneRasterHeldCount && !m_gpuSceneNativeSuffixPresent &&
    std::ranges::none_of(PlacementLayers(), [](const auto& layer) {
        return layer.ready && layer.runtime->castDirectionalShadows;
    }) &&
    m_viewportResources.directionalShadows.Valid() &&
    cascadeViewBase + NUM_CASCADES <= m_renderViews.Count();
constexpr uint32_t allTiles = (1u << NUM_CASCADES) - 1u;
uint32_t reuseTiles = 0;
std::array<CascadeDepthInputs, smvk::kMaxCascades> nextDepthInputs{};
if (cacheableCascades) {
    const glm::vec3 fwd = glm::normalize(m_cameraPositioner.getForward());
    const bool depthCull = m_sdsmStatsValid && m_sdsmCutCooldown == 0 &&
                           glm::dot(m_sunLightDir, fwd) > 0.0f;
    for (uint32_t ci = 0; ci < NUM_CASCADES; ++ci) {
        auto& key = nextDepthInputs[ci];
        key.world = m_world;
        key.atlas = m_viewportResources.directionalShadows.image;
        key.vs = m_gpuSceneShadowVsModule;
        key.fs = m_gpuSceneShadowFsModule;
        key.topology = m_world->gpuSceneTopologyRevision;
        key.geometry = m_gpuSceneGeometryRevision;
        key.transforms = m_world->m_hierarchy.globalTransformRevision;
        key.instances = m_gpuSceneDatabase.instances.Revision();
        key.meshes = m_gpuSceneDatabase.meshes.Revision();
        key.lods = m_gpuSceneDatabase.lods.Revision();
        key.submeshes = m_gpuSceneDatabase.submeshes.Revision();
        key.materials = m_world->materialValueRevision;
        key.materialTopology = m_world->materialTopologyRevision;
        key.registry = m_world->materialTextureRegistryRevision;
        key.textures = m_context->NonCubeTextureBindingRevision();
        key.lightVP = m_renderViews.Get(cascadeViewBase + ci).m_viewProjectionMatrix;
        key.eye = m_cameraPositioner.cameraPosition_;
        key.sun = m_sunLightDir;
        key.depthCull = depthCull ? glm::vec4(fwd, m_sdsmMax * 1.05f) : glm::vec4(0.0f);
        key.receiverPlanes = receivers[1u + ci].planes;
        key.receiverCount = receivers[1u + ci].count;
        key.viewportHeight = renderExtent.height;
        key.lodBudget = m_shadowLodPixelBudget;
        key.density = m_cascadeTexelDensity[ci];
        key.minTexels = m_headlessPins.shadowMinCasterTexels;
        key.farSplit = m_cascadeSplitsDbg[NUM_CASCADES];
        key.lodEnabled = m_lodEnabled;
        if (!m_cameraCutThisFrame && (m_validCascadeDepth & (1u << ci)) &&
            key == m_cascadeDepthInputs[ci])
            reuseTiles |= 1u << ci;
    }
}
// Only completed, fully GPU-owned draws may republish valid tiles.
m_validCascadeDepth = 0;
if (shadowProgramsReady && !fusedActive && !m_hierarchyRenderActive && reuseTiles != allTiles) {
    bool programsReady = m_gpuSceneCullProgram.shaderCount == 1 &&
                         m_gpuSceneRasterBuildProgram.shaderCount == 1;
    for (const auto& program : m_gpuSceneCompactPrograms)
        programsReady &= program.shaderCount == 1;
    for (const auto& program : m_gpuSceneWorkPrograms)
        programsReady &= program.shaderCount == 1;
    for (const auto& program : m_gpuSceneWorkScanPrograms)
        programsReady &= program.shaderCount == 1;

    const uint32_t flight = fb.frameIndex;
    const bool ownerReady = !m_gpuSceneRasterOwnerMaskBuffers[flight].empty() &&
                            !m_gpuSceneRasterOwnerMaskLogical[flight].empty();
    const uint64_t ownerMaskBda = ownerReady
        ? m_context->GetBufferDeviceAddress(m_gpuSceneRasterOwnerMaskBuffers[flight]) : 0u;
    const auto addresses = m_gpuSceneUploader.DeviceAddresses(*m_context, flight);
    if (programsReady && ownerMaskBda != 0 && addresses.instances != 0) {
        // Coarse ticket selection is spatial, never a World::drawItems walk.
        // FrameArena allocations remain valid until the recording callbacks
        // have copied the entire compute push data.
        const auto ticketStart = std::chrono::steady_clock::now();
        const auto tickets = m_gpuSceneSync.LeafTicketsFrame(m_gpuSceneDatabase);
        const double ticketMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ticketStart)
                .count();
        const glm::dvec3 origin(m_cameraPositioner.cameraPosition_);
        // SHARED COARSE SELECTION (one pass, not four). A conservative union
        // of the cascade frusta: the CSM boxes all sit within the split far
        // of the shared origin, so a bounding box with that half-extent admits
        // every caster any cascade can reach while still rejecting the distant
        // leaves no cascade sees. The union only gates which leaves reach the
        // GPU at all — each cascade keeps its own frustum test below, so
        // off-camera casters survive the per-view cull.
        float shadowFar = m_cascadeSplitsDbg[NUM_CASCADES];
        if (!(shadowFar > 0.0f) || !std::isfinite(shadowFar))
            shadowFar = CascadeFar();
        const double cascadeRadius = double(shadowFar);
        const tour::gpu_scene::RelativeFrustum unionFrustum{
            origin,
            {glm::dvec4(1.0, 0.0, 0.0, cascadeRadius),
             glm::dvec4(-1.0, 0.0, 0.0, cascadeRadius),
             glm::dvec4(0.0, 1.0, 0.0, cascadeRadius),
             glm::dvec4(0.0, -1.0, 0.0, cascadeRadius),
             glm::dvec4(0.0, 0.0, 1.0, cascadeRadius),
             glm::dvec4(0.0, 0.0, -1.0, cascadeRadius)}};
        // A shared selection is only a fast path. Every cascade still
        // covers its entire visible set on every frame.
        const std::span<const tour::gpu_scene::LeafTicket> batchSpan(tickets);
        const auto selectStart = std::chrono::steady_clock::now();
        const auto selected = tour::gpu_scene::SelectPassedInstanceRangesFrame(
            m_gpuSceneDatabase, batchSpan, unionFrustum,
            tour::gpu_scene::CandidateMode::Frustum, tour::gpu_scene::MaxPassedLeafRanges,
            tour::gpu_scene::MaxShadowBatchCandidates);
        const double selectMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - selectStart)
                .count();
        const auto prepStart = std::chrono::steady_clock::now();

        // ---- Shadow-caster HZB occlusion context (built once per frame) ----
        // Projects each caster's swept shadow volume into the MAIN view and
        // tests it against the main view's reversed-Z MIN pyramid. The shadow
        // passes run before this frame's HZB build, so this reads the PREVIOUS
        // frame's pyramid (temporals[slot].hiz[1 - frameIndex]) — one frame
        // stale. A stale pyramid can only under-occlude on disocclusion (a
        // freshly-revealed receiver briefly keeps its caster), never drop a
        // still-visible shadow, so the test stays conservative.
        tour::gpu_scene::GpuSceneShadowHizView shadowHizCtx{};
        bool shadowHizReady = false;
        smvk::LogicalBufferHandle shadowHizSrcLogical{};
        if (s_shadowHzb) {
            const uint32_t hizSlot = m_gfxRenderer.LastSlot();
            if (hizSlot != UINT32_MAX &&
                hizSlot < m_gfxRenderer.gfx.temporals.size() &&
                hizSlot < m_gfxRenderer.gfx.views.size()) {
                const uint32_t prevFlight = 1u - m_gfxRenderer.gfx.views[hizSlot].frameIndex;
                const auto& prevHz = m_gfxRenderer.gfx.temporals[hizSlot].hiz[prevFlight];
                const uint64_t hizBda = prevHz.buffer.empty()
                    ? 0u
                    : m_context->GetBufferDeviceAddress(prevHz.buffer);
                const bool hizOcclusion =
                    (uint32_t(m_gfxRenderer.config.cullFlags) &
                     uint32_t(tour::CullFlagBit_HzbOcclusion)) != 0u;
                const uint32_t mainView = m_renderViews.MainViewIndex();
                if (hizBda != 0 && prevHz.mipCount != 0u && prevHz.width != 0u &&
                    prevHz.height != 0u && hizOcclusion && m_sdsmStatsValid &&
                    mainView != smvk::RenderViewSet::kInvalidIndex) {
                    const auto packedMain = tour::gpu_scene::MakeGpuSceneRenderView(
                        m_renderViews.Get(mainView), mainView, origin);
                    if (packedMain.valid) {
                        shadowHizCtx.mainViewProj = frameData.relativeViewProj;
                        shadowHizCtx.sunDirAndSweep =
                            glm::vec4(glm::normalize(m_sunLightDir), shadowFar);
                        shadowHizCtx.depthRange =
                            glm::vec4(default_near_clip, m_sdsmMax, 0.0f, 0.0f);
                        shadowHizCtx.hzbDesc =
                            glm::uvec4(prevHz.width, prevHz.height, prevHz.mipCount, 1u);
                        shadowHizCtx.hzb = hizBda;
                        shadowHizSrcLogical = prevHz.logical;
                        shadowHizReady = true;
                    }
                }
            }
        }
        // Always create + upload the context (128 B) so the shader never sees a
        // null pointer; hzbDesc.w = 0 disarms the test when not ready.
        if (m_gpuSceneShadowHizBuffers[flight].empty()) {
            m_gpuSceneShadowHizBuffers[flight] = m_context->CreateBuffer(
                sizeof(tour::gpu_scene::GpuSceneShadowHizView),
                smvk::BufferType_Storage, "GPUScene shadow HZB context");
            if (!m_gpuSceneShadowHizBuffers[flight].empty())
                m_gpuSceneShadowHizLogical[flight] = m_rendergraph->AddExternalBuffer(
                    m_gpuSceneShadowHizBuffers[flight], "GPUScene shadow HZB context");
        }
        uint64_t shadowHizBda = 0u;
        if (!m_gpuSceneShadowHizBuffers[flight].empty()) {
            if (!shadowHizReady)
                shadowHizCtx = {}; // disarmed (hzbDesc.w = 0)
            m_context->UploadDataToBuffer(
                m_gpuSceneShadowHizBuffers[flight], &shadowHizCtx, sizeof(shadowHizCtx),
                smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderRead);
            shadowHizBda = m_context->GetBufferDeviceAddress(
                m_gpuSceneShadowHizBuffers[flight]);
        }
        // One-shot HZB cull readiness diagnostic (frame 30).
        {
            static bool loggedHzb = false;
            if (!loggedHzb && m_frameCounter == 30u) {
                loggedHzb = true;
                const uint32_t hzSlot = m_gfxRenderer.LastSlot();
                const bool slotOk = hzSlot != UINT32_MAX &&
                    hzSlot < m_gfxRenderer.gfx.temporals.size() &&
                    hzSlot < m_gfxRenderer.gfx.views.size();
                uint32_t pw = 0, ph = 0, pm = 0;
                if (slotOk) {
                    const uint32_t pf = 1u - m_gfxRenderer.gfx.views[hzSlot].frameIndex;
                    const auto& pz = m_gfxRenderer.gfx.temporals[hzSlot].hiz[pf];
                    pw = pz.width; ph = pz.height; pm = pz.mipCount;
                }
                const bool hizOcc = (uint32_t(m_gfxRenderer.config.cullFlags) &
                    uint32_t(tour::CullFlagBit_HzbOcclusion)) != 0u;
                std::fprintf(stderr,
                             "[ShadowHiz] ready=%d hizBda=%llu prevHz=%ux%u mips=%u "
                             "hizOcc=%d sdsmValid=%d zMax=%.1f\n",
                             shadowHizReady ? 1 : 0,
                             (unsigned long long)shadowHizBda,
                             pw, ph, pm, hizOcc ? 1 : 0,
                             m_sdsmStatsValid ? 1 : 0,
                             shadowHizCtx.depthRange.y);
            }
        }

        // A shared overflow says nothing about whether an individual cascade
        // fits. Retry from the complete ticket set, keeping the direct path
        // for every cascade that cannot publish a complete GPU submission.
        const auto pin = m_headlessPins.shadowCpuCascadeLeaves;
        const bool perCascade = tour::gpu_scene::SelectShadowLeavesPerCascade(
            selected.status, pin == OnOffPin::On, pin == OnOffPin::Off);
        uint32_t overflowMask = 0;
        uint32_t readyMask = reuseTiles;
        size_t extraCount = 0;
        uint32_t splitMask = 0;
        const bool sharedOverflow =
            selected.status == tour::gpu_scene::CandidateStatus::CapacityExceeded;
        // At altitude the shared eye box can miss the whole scene. Check
        // the actual light frusta before claiming an empty cascade: a
        // caster outside that box can still project into the light view.
        const bool verifyEmpty = selected.Valid() && !batchSpan.empty() &&
                                 selected.candidateCount == 0;
        uint32_t emptyMask = 0;
        if (perCascade || sharedOverflow || (selected.Valid() && !batchSpan.empty())) {
            for (uint32_t ci = 0; ci < NUM_CASCADES; ++ci) {
                if (reuseTiles & (1u << ci))
                    continue;
                const uint32_t sourceView = cascadeViewBase + ci;
                if (sourceView >= m_renderViews.Count())
                    break;
                auto packed = tour::gpu_scene::MakeGpuSceneRenderView(
                    m_renderViews.Get(sourceView), sourceView, origin);
                packed.raster.origin.high.w = frameData.time;
                if (!packed.valid)
                    continue;
                const auto frustum = tour::gpu_scene::LegacyRelativeFrustum(
                    m_renderViews.Get(sourceView), origin);
                using Batch = tour::gpu_scene::FrameCandidateSelection;
                tour::FrameVector<Batch> batches{
                    tour::LinearAllocatorSTL<Batch>{&tour::FrameAllocator()}};
                if (perCascade || sharedOverflow || verifyEmpty) {
                    // A forced shared-frustum selection still needs multiple
                    // dispatches on overflow. Fine culling uses the actual view.
                    const auto status = tour::gpu_scene::SelectShadowBatchesFrame(
                        m_gpuSceneDatabase, batchSpan,
                        (perCascade || verifyEmpty) ? frustum : unionFrustum, batches);
                    if (status != tour::gpu_scene::CandidateStatus::Ok) {
                        if (status == tour::gpu_scene::CandidateStatus::CapacityExceeded)
                            overflowMask |= 1u << ci;
                        continue;
                    }
                } else {
                    batches.push_back(selected);
                }
                if (batches.empty()) {
                    // Only a successful selection over real tickets can
                    // retire the direct fallback. Invalid views, missing
                    // snapshots and failures above retain full coverage.
                    if (!batchSpan.empty()) {
                        gpuCascades[ci].culledAll = true;
                        emptyMask |= 1u << ci;
                    }
                    continue;
                }
                const auto prepareBatch = [&](const Batch& cascadeSelected,
                                              tour::gpu_scene::CandidateValidator& validator,
                                              GpuSceneCascadeFlight& resources,
                                              GpuCascadeSubmission& result) {
                    tour::gpu_scene::InstanceCullGpuPush cull{};
                    tour::gpu_scene::CompactCountPush count{};
                    tour::gpu_scene::CompactPrefixPush prefix{};
                    tour::gpu_scene::CompactScatterPush scatter{};
                    tour::gpu_scene::WorkSelectPush workSelect{};
                    tour::gpu_scene::WorkPrefixPush workPrefix{};
                    tour::gpu_scene::WorkScatterPush workScatter{};
                    tour::gpu_scene::ParallelWorkBlockPush workBlock{};
                    tour::gpu_scene::ParallelWorkGroupPush workGroups{};
                    tour::gpu_scene::ParallelWorkAddPush workAdd{};
                    tour::gpu_scene::RasterWorkDrawBuildPush raster{};
                    smvk::BufferHandle commands{};
                    const uint32_t candidates = cascadeSelected.candidateCount;
                    if (!validator.Prepare(*m_context, flight, m_gpuSceneDatabase, addresses,
                                           cascadeSelected, frustum, cull, false, receivers[1u + ci]))
                        return false;
                    cull.ownerGenerations = ownerMaskBda;
                    cull.counts2.w = 1u;
                    cull.counts2.z |= 2u; // shadow-caster-only cull
                    if (shadowHizReady && shadowHizBda != 0u) {
                        cull.shadowHiz = shadowHizBda;
                        cull.counts2.z |= 4u; // swept-volume HZB occlusion armed
                    }
                    // Furthest-visible-depth shadow early-out: cull casters whose
                    // shadow (extruded along the sun direction) can only land deeper
                    // than the furthest visible surface. Armed only when the sun
                    // travels AWAY from the camera (the shadow deepens) — otherwise
                    // a deep caster's shadow can fall back onto a visible surface and
                    // must be kept. Stale SDSM stats (teleport cut) disarm it.
                    {
                        const glm::vec3 camFwd = glm::normalize(m_cameraPositioner.getForward());
                        const bool shadowDeepens = glm::dot(m_sunLightDir, camFwd) > 0.0f;
                        const float furthestDepth =
                            (m_sdsmStatsValid && m_sdsmCutCooldown == 0 && shadowDeepens)
                                ? m_sdsmMax * 1.05f
                                : 0.0f;
                        cull.shadowCullParams = glm::vec4(camFwd, furthestDepth);
                        static bool logged = false;
                        if (!logged) {
                            logged = true;
                            std::fprintf(stderr,
                                         "[ShadowCull] sun=(%.3f,%.3f,%.3f) fwd=(%.3f,%.3f,%.3f) "
                                         "deepens=%d maxDepth=%.1f earlyOut=%.1f\n",
                                         m_sunLightDir.x, m_sunLightDir.y, m_sunLightDir.z,
                                         camFwd.x, camFwd.y, camFwd.z, shadowDeepens ? 1 : 0,
                                         m_sdsmMax, furthestDepth);
                        }
                    }
                    if (!validator.PrepareCompaction(*m_context, flight, candidates,
                                                     count, prefix, scatter) ||
                        !validator.PrepareWorkExpansion(*m_context, flight, m_gpuSceneDatabase,
                                                        addresses, candidates,
                                                        workSelect, workPrefix, workScatter) ||
                        !validator.PrepareParallelWorkPrefix(*m_context, flight,
                                                             workBlock, workGroups, workAdd,
                                                             workScatter) ||
                        !validator.PrepareRasterCommands(
                            *m_context, flight,
                            m_gpuScenePersistentGeometry.DeviceAddress(*m_context, flight),
                            m_gpuScenePersistentGeometry.Count(flight),
                            m_gpuScenePersistentGeometry.AliasAddress(*m_context, flight),
                            m_gpuScenePersistentGeometry.AliasCount(flight),
                            raster, commands, /*directionalShadow=*/true))
                        return false;
                    workSelect.minCasterRadius = shadowMinCasterRadius(packed);
                    workSelect.SetLodEye(
                        cameraRaster.origin,
                        tour::gpu_scene::ShadowLodBudget(m_shadowLodPixelBudget,
                                                        m_headlessPins.shadowFarLodScale, ci, NUM_CASCADES));
                    workSelect.lodProjection =
                        glm::vec4(float(renderExtent.height),
                                  glm::radians(kCameraFovYDegrees),
                                  m_lodEnabled ? 1.0f : 0.0f, shadowTexelsPerWorldUnit(packed, ci));

                    if (resources.viewBuffer.empty()) {
                        resources.viewBuffer = m_context->CreateBuffer(
                            sizeof(tour::gpu_scene::RasterViewData), smvk::BufferType_Storage,
                            "GPUScene shadow raster RenderView");
                        if (!resources.viewBuffer.empty())
                            resources.viewLogical = m_rendergraph->AddExternalBuffer(
                                resources.viewBuffer, "GPUScene shadow raster RenderView");
                    }
                    const smvk::BufferHandle work = validator.RasterWorkBuffer(flight);
                    const uint64_t workBda = validator.RasterWorkAddress(*m_context, flight);
                    if (resources.viewBuffer.empty() || resources.viewLogical.empty() ||
                        work.empty() || workBda == 0 || commands.empty())
                        return false;
                    if (resources.indirectBacking != commands) {
                        if (!resources.indirectLogical.empty())
                            m_rendergraph->FreeBuffer(resources.indirectLogical);
                        resources.indirectLogical =
                            m_rendergraph->AddExternalBuffer(commands, "GPUScene shadow indirect");
                        resources.indirectBacking = commands;
                    }
                    if (resources.workBacking != work) {
                        if (!resources.workLogical.empty())
                            m_rendergraph->FreeBuffer(resources.workLogical);
                        resources.workLogical =
                            m_rendergraph->AddExternalBuffer(work, "GPUScene shadow work");
                        resources.workBacking = work;
                    }
                    if (resources.indirectLogical.empty() || resources.workLogical.empty())
                        return false;
                    m_context->UploadDataToBuffer(
                        resources.viewBuffer, &packed.raster, sizeof(packed.raster),
                        smvk::PipelineStageBit_Vertex, smvk::AccessFlags::ShaderRead);
                    const uint64_t viewBda =
                        m_context->GetBufferDeviceAddress(resources.viewBuffer);
                    if (!viewBda)
                        return false;
                    result.ready = true;
                    result.commands = commands;
                    result.capacity = raster.commandCapacity;
                    result.counted = raster.reserved <= smvk::CountedIndirectLimit() &&
                                     !interleaveRequested;
                    if (result.counted)
                        raster.directionalShadow = 2u;
                    result.indirectLogical = resources.indirectLogical;
                    result.workLogical = resources.workLogical;
                    result.viewLogical = resources.viewLogical;
                    result.vs = {workBda, addresses.instances, viewBda,
                                 uint32_t(m_gpuSceneDatabase.instances.Size()),
                                 raster.commandCapacity};
                    attachCascadePose(result.vs);

                    // All scratch is owned per flight by the candidate validator.
                    // This pass must precede the first cascade render pass.
                    auto& pass = m_rendergraph->AddComputePass("GPUSceneCascadeBuild");
                    smvk::BufferSyncRequest write{};
                    write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                    write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
                    pass.AddBufferHint(result.indirectLogical, write);
                    pass.AddBufferHint(result.workLogical, write);
                    smvk::BufferSyncRequest ownerRead{};
                    ownerRead.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                    ownerRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                    pass.AddBufferHint(m_gpuSceneRasterOwnerMaskLogical[flight], ownerRead);
                    // Shadow HZB occlusion inputs: the per-flight context buffer (CPU
                    // upload) and the previous frame's main-view pyramid (cross-frame,
                    // fence-complete — a read hint keeps the graph barrier honest).
                    if (shadowHizReady && shadowHizBda != 0u) {
                        smvk::BufferSyncRequest hizRead{};
                        hizRead.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
                        hizRead.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
                        pass.AddBufferHint(m_gpuSceneShadowHizLogical[flight], hizRead);
                        if (!shadowHizSrcLogical.empty())
                            pass.AddBufferHint(shadowHizSrcLogical, hizRead);
                    }
                    GpuSceneCascadeBuildFrame& buildFrame =
                        m_rendergraph->PassFrameData<GpuSceneCascadeBuildFrame>(pass);
                    buildFrame.cullProgram = &m_gpuSceneCullProgram;
                    buildFrame.compactPrograms = m_gpuSceneCompactPrograms.data();
                    buildFrame.workPrograms = m_gpuSceneWorkPrograms.data();
                    buildFrame.workScanPrograms = m_gpuSceneWorkScanPrograms.data();
                    buildFrame.rasterProgram = &m_gpuSceneRasterBuildProgram;
                    buildFrame.cull = cull;
                    buildFrame.count = count;
                    buildFrame.prefix = prefix;
                    buildFrame.scatter = scatter;
                    buildFrame.workSelect = workSelect;
                    buildFrame.workBlock = workBlock;
                    buildFrame.workGroups = workGroups;
                    buildFrame.workAdd = workAdd;
                    buildFrame.workScatter = workScatter;
                    buildFrame.raster = raster;
                    buildFrame.candidates = candidates;
                    pass.SetRecordFn(&RecordGpuSceneCascadeBuild);
                    validator.MarkDispatched(flight);
                    return true;
                };
                // Publish atomically. A failed later dispatch must never leave
                // a partial cascade marked ready or double-draw earlier batches.
                GpuCascadeSubmission first{};
                if (!prepareBatch(batches.front(), m_gpuSceneCascadeValidators[ci],
                                  m_gpuSceneCascadeFlights[ci][flight], first))
                    continue;
                if (batches.size() > 1) {
                    const size_t count = batches.size() - 1;
                    auto* extra = static_cast<GpuCascadeSubmission*>(smvk::FrameArena().Allocate(
                        count * sizeof(GpuCascadeSubmission), alignof(GpuCascadeSubmission)));
                    size_t n = 0;
                    for (; n < count; ++n) {
                        if (extraCount == m_cascadeOverflowBatches.size())
                            m_cascadeOverflowBatches.push_back(std::make_unique<CascadeOverflowBatch>());
                        auto& slot = *m_cascadeOverflowBatches[extraCount++];
                        slot.validator.BeginFlight(*m_context, flight);
                        if (!prepareBatch(batches[n + 1], slot.validator, slot.flights[flight],
                                          *std::construct_at(extra + n)))
                            break;
                    }
                    if (n != count)
                        continue;
                    first.additional = {extra, count};
                    splitMask |= 1u << ci;
                }
                gpuCascades[ci] = first;
            }
        }
        for (uint32_t ci = 0; ci < NUM_CASCADES; ++ci)
            if (gpuCascades[ci].ready)
                readyMask |= 1u << ci;
        const double prepMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - prepStart)
                .count();
        if (m_frameCounter % 60 == 0) {
            std::fprintf(stderr,
                         "[GpuSceneShadow] ticket %.3f ms | coarse %.3f ms (%u candidates, radius %.1f m) | "
                         "tickets %zu rejected %u unculled %u status %u | prep %.3f ms "
                         "perCascade=%d readyMask=0x%x emptyMask=0x%x overflowMask=0x%x splitMask=0x%x extraBatches=%zu\n",
                         ticketMs, selectMs, selected.candidateCount, shadowFar,
                         tickets.size(), selected.rejectedLeaves, selected.unculledLeaves,
                         static_cast<uint32_t>(selected.status), prepMs,
                         int(perCascade), readyMask, emptyMask, overflowMask, splitMask, extraCount);
        }
    }
}

// Fused multi-view cascade path: the shared fused verdict stream (Main +
// cascades) drives each cascade's expand -> compact -> work -> scan -> raster,
// so the per-cascade CPU coarse selector + cull are skipped. Each cascade's
// expand reads the SAME fused verdicts with its own view bit and the
// shadow-caster filter (CastShadow).
if (fusedActive && shadowProgramsReady) {
    const uint32_t flight = fb.frameIndex;
    const uint32_t instanceCount = m_gpuSceneDatabase.instances.Size();
    const uint64_t fusedBda = m_gpuVisibilityRuntime.FusedVerdictAddress(*m_context, flight);
    const glm::dvec3 origin(m_cameraPositioner.cameraPosition_);
    const auto addresses = m_gpuSceneUploader.DeviceAddresses(*m_context, flight);
    if (fusedBda != 0 && instanceCount > 0u && addresses.instances != 0) {
        for (uint32_t ci = 0; ci < NUM_CASCADES; ++ci) {
            const uint32_t sourceView = cascadeViewBase + ci;
            if (sourceView >= m_renderViews.Count())
                break;
            auto packed = tour::gpu_scene::MakeGpuSceneRenderView(
                m_renderViews.Get(sourceView), sourceView, origin);
            packed.raster.origin.high.w = frameData.time;
            if (!packed.valid)
                continue;
            auto& validator = m_gpuSceneCascadeValidators[ci];
            tour::gpu_scene::FusedExpandPush expandPush{};
            tour::gpu_scene::CompactCountPush countPush{};
            tour::gpu_scene::CompactPrefixPush prefixPush{};
            tour::gpu_scene::CompactScatterPush scatterPush{};
            tour::gpu_scene::WorkSelectPush workSelect{};
            tour::gpu_scene::WorkPrefixPush workPrefix{};
            tour::gpu_scene::WorkScatterPush workScatter{};
            tour::gpu_scene::ParallelWorkBlockPush workBlock{};
            tour::gpu_scene::ParallelWorkGroupPush workGroups{};
            tour::gpu_scene::ParallelWorkAddPush workAdd{};
            tour::gpu_scene::RasterWorkDrawBuildPush rasterPush{};
            smvk::BufferHandle rasterCommands{};
            if (!validator.PrepareFusedVerdicts(*m_context, flight, instanceCount) ||
                !validator.PrepareCompaction(*m_context, flight, instanceCount, countPush,
                                             prefixPush, scatterPush) ||
                !validator.PrepareWorkExpansion(*m_context, flight, m_gpuSceneDatabase,
                                                addresses, instanceCount, workSelect,
                                                workPrefix, workScatter) ||
                !validator.PrepareParallelWorkPrefix(*m_context, flight, workBlock,
                                                     workGroups, workAdd, workScatter) ||
                !validator.PrepareRasterCommands(
                    *m_context, flight,
                    m_gpuScenePersistentGeometry.DeviceAddress(*m_context, flight),
                    m_gpuScenePersistentGeometry.Count(flight),
                    m_gpuScenePersistentGeometry.AliasAddress(*m_context, flight),
                    m_gpuScenePersistentGeometry.AliasCount(flight),
                    rasterPush, rasterCommands, /*directionalShadow=*/true))
                continue;
            workSelect.minCasterRadius = shadowMinCasterRadius(packed);
            workSelect.SetLodEye(
                cameraRaster.origin,
                tour::gpu_scene::ShadowLodBudget(m_shadowLodPixelBudget,
                                                m_headlessPins.shadowFarLodScale, ci, NUM_CASCADES));
            // Shadow LOD uses the light-space texel footprint (w = texels per
            // world unit for this cascade, 0 = perspective), NOT the main-view
            // pixel metric — so the budget is in shadow texels and actually
            // simplifies distant casters.
            workSelect.lodProjection =
                glm::vec4(float(renderExtent.height), glm::radians(kCameraFovYDegrees),
                          m_lodEnabled ? 1.0f : 0.0f, shadowTexelsPerWorldUnit(packed, ci));
            const uint64_t denseBda =
                m_context->GetBufferDeviceAddress(validator.VerdictBuffer(flight));
            if (denseBda == 0)
                continue;
            expandPush.fused = fusedBda;
            expandPush.verdicts = denseBda;
            expandPush.counts =
                glm::uvec4(instanceCount, 1u << (1u + ci), 1u /* shadow filter */, 0u);

            auto& resources = m_gpuSceneCascadeFlights[ci][flight];
            if (resources.viewBuffer.empty()) {
                resources.viewBuffer = m_context->CreateBuffer(
                    sizeof(tour::gpu_scene::RasterViewData), smvk::BufferType_Storage,
                    "GPUScene shadow raster RenderView");
                if (!resources.viewBuffer.empty())
                    resources.viewLogical = m_rendergraph->AddExternalBuffer(
                        resources.viewBuffer, "GPUScene shadow raster RenderView");
            }
            const smvk::BufferHandle work = validator.RasterWorkBuffer(flight);
            const uint64_t workBda = validator.RasterWorkAddress(*m_context, flight);
            if (resources.viewBuffer.empty() || resources.viewLogical.empty() ||
                work.empty() || workBda == 0 || rasterCommands.empty())
                continue;
            if (resources.indirectBacking != rasterCommands) {
                if (!resources.indirectLogical.empty())
                    m_rendergraph->FreeBuffer(resources.indirectLogical);
                resources.indirectLogical = m_rendergraph->AddExternalBuffer(
                    rasterCommands, "GPUScene shadow indirect");
                resources.indirectBacking = rasterCommands;
            }
            if (resources.workBacking != work) {
                if (!resources.workLogical.empty())
                    m_rendergraph->FreeBuffer(resources.workLogical);
                resources.workLogical =
                    m_rendergraph->AddExternalBuffer(work, "GPUScene shadow work");
                resources.workBacking = work;
            }
            if (resources.indirectLogical.empty() || resources.workLogical.empty())
                continue;
            m_context->UploadDataToBuffer(resources.viewBuffer, &packed.raster,
                                          sizeof(packed.raster),
                                          smvk::PipelineStageBit_Vertex,
                                          smvk::AccessFlags::ShaderRead);
            const uint64_t viewBda = m_context->GetBufferDeviceAddress(resources.viewBuffer);
            if (!viewBda)
                continue;
            auto& result = gpuCascades[ci];
            result.ready = true;
            result.commands = rasterCommands;
            result.capacity = rasterPush.commandCapacity;
            result.indirectLogical = resources.indirectLogical;
            result.workLogical = resources.workLogical;
            result.viewLogical = resources.viewLogical;
            result.vs = {workBda, addresses.instances, viewBda, instanceCount,
                         rasterPush.commandCapacity};
            attachCascadePose(result.vs);

            const uint32_t groups = (instanceCount + 63u) / 64u;
            auto& pass = m_rendergraph->AddComputePass("GpuSceneCascadeBuildFused");
            smvk::BufferSyncRequest write{};
            write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
            pass.AddBufferHint(result.indirectLogical, write);
            smvk::BufferSyncRequest read{};
            read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
            pass.AddBufferHint(m_gpuVisibilityVerdictLogical[flight], read);
            pass.AddBufferHint(result.workLogical, write);
            GpuSceneCascadeBuildFusedFrame& fusedFrame =
                m_rendergraph->PassFrameData<GpuSceneCascadeBuildFusedFrame>(pass);
            fusedFrame.expandProgram = &m_gpuVisibilityExpandProgram;
            fusedFrame.compactPrograms = m_gpuSceneCompactPrograms.data();
            fusedFrame.workPrograms = m_gpuSceneWorkPrograms.data();
            fusedFrame.workScanPrograms = m_gpuSceneWorkScanPrograms.data();
            fusedFrame.rasterProgram = &m_gpuSceneRasterBuildProgram;
            fusedFrame.expandPush = expandPush;
            fusedFrame.countPush = countPush;
            fusedFrame.prefixPush = prefixPush;
            fusedFrame.scatterPush = scatterPush;
            fusedFrame.workSelect = workSelect;
            fusedFrame.workPrefix = workPrefix;
            fusedFrame.workScatter = workScatter;
            fusedFrame.workBlock = workBlock;
            fusedFrame.workGroups = workGroups;
            fusedFrame.workAdd = workAdd;
            fusedFrame.rasterPush = rasterPush;
            fusedFrame.groups = groups;
            fusedFrame.instanceCount = instanceCount;
            pass.SetRecordFn(&RecordGpuSceneCascadeBuildFused);
            validator.MarkDispatched(flight);
        }
    }
}

// Hierarchical-instancing shadow-caster chain: re-cull the Main hierarchy
// production's expanded instance buffer (flat non-cell root + composed
// placement*local cells) per cascade against the cascade frustum with a
// CastShadow filter, then compact -> work -> raster produces the cascade's
// shadow casters. Placement culling passes off-screen casters through for
// per-view rejection in the cascade frustum.
if (m_hierarchyRenderActive && shadowProgramsReady && m_gpuSceneRasterDrawActive &&
    m_hierarchyExpandedBda != 0 && m_hierarchyExpandedCount != 0) {
    const uint32_t flight = fb.frameIndex;
    const uint32_t totalRows = m_hierarchyExpandedCount;
    const glm::dvec3 origin(m_cameraPositioner.cameraPosition_);
    const bool chainReady =
        m_hierarchyInstanceCullProgram.shaderCount == 1 &&
        m_gpuSceneCompactPrograms[0].shaderCount == 1 &&
        m_gpuSceneCompactPrograms[1].shaderCount == 1 &&
        m_gpuSceneCompactPrograms[2].shaderCount == 1 &&
        m_gpuSceneWorkPrograms[0].shaderCount == 1 &&
        m_gpuSceneWorkPrograms[1].shaderCount == 1 &&
        m_gpuSceneWorkPrograms[2].shaderCount == 1 &&
        m_gpuSceneWorkScanPrograms[0].shaderCount == 1 &&
        m_gpuSceneWorkScanPrograms[1].shaderCount == 1 &&
        m_gpuSceneWorkScanPrograms[2].shaderCount == 1 &&
        m_gpuSceneRasterBuildProgram.shaderCount == 1;
    if (chainReady) {
        for (uint32_t ci = 0; ci < NUM_CASCADES; ++ci) {
            const uint32_t sourceView = cascadeViewBase + ci;
            if (sourceView >= m_renderViews.Count())
                break;
            auto packed = tour::gpu_scene::MakeGpuSceneRenderView(
                m_renderViews.Get(sourceView), sourceView, origin);
            packed.raster.origin.high.w = frameData.time;
            if (!packed.valid)
                continue;
            const tour::gpu_scene::RelativeFrustum cascadeFrustum =
                tour::gpu_scene::LegacyRelativeFrustum(m_renderViews.Get(sourceView), origin);
            tour::gpu_scene::HierarchyCullGpuView cullViewData{};
            cullViewData.receivers = receivers[1u + ci];
            if (!tour::gpu_scene::PackInstanceCullView(cascadeFrustum, cullViewData.frustum))
                continue;
            const auto cascadeCandidates = selection.View(1u + ci);
            const uint32_t candidates = cascadeCandidates.candidates;
            auto& validator = m_gpuSceneCascadeValidators[ci];
            tour::gpu_scene::CompactCountPush countPush{};
            tour::gpu_scene::CompactPrefixPush prefixPush{};
            tour::gpu_scene::CompactScatterPush scatterPush{};
            tour::gpu_scene::WorkSelectPush workSelect{};
            tour::gpu_scene::WorkPrefixPush workPrefix{};
            tour::gpu_scene::WorkScatterPush workScatter{};
            tour::gpu_scene::ParallelWorkBlockPush workBlock{};
            tour::gpu_scene::ParallelWorkGroupPush workGroups{};
            tour::gpu_scene::ParallelWorkAddPush workAdd{};
            tour::gpu_scene::RasterWorkDrawBuildPush rasterPush{};
            smvk::BufferHandle rasterCommands{};
            const auto addresses = m_gpuSceneUploader.DeviceAddresses(*m_context, flight);
            if (!validator.PrepareFusedVerdicts(*m_context, flight, candidates) ||
                !validator.PrepareCompaction(
                    *m_context, flight, candidates, countPush, prefixPush, scatterPush) ||
                !validator.PrepareWorkExpansion(*m_context,
                                                flight,
                                                m_gpuSceneDatabase,
                                                addresses,
                                                candidates,
                                                workSelect,
                                                workPrefix,
                                                workScatter,
                                                m_hierarchyExpandedBda,
                                                totalRows) ||
                !validator.PrepareParallelWorkPrefix(
                    *m_context, flight, workBlock, workGroups, workAdd, workScatter) ||
                !validator.PrepareRasterCommands(
                    *m_context,
                    flight,
                    m_gpuScenePersistentGeometry.DeviceAddress(*m_context, flight),
                    m_gpuScenePersistentGeometry.Count(flight),
                    m_gpuScenePersistentGeometry.AliasAddress(*m_context, flight),
                    m_gpuScenePersistentGeometry.AliasCount(flight),
                    rasterPush,
                    rasterCommands, /*directionalShadow=*/true))
                continue;
            workSelect.minCasterRadius = shadowMinCasterRadius(packed);
            workSelect.SetLodEye(
                cameraRaster.origin,
                tour::gpu_scene::ShadowLodBudget(m_shadowLodPixelBudget,
                                                m_headlessPins.shadowFarLodScale, ci, NUM_CASCADES));
            // Shadow LOD uses the light-space texel footprint (w = texels per
            // world unit for this cascade, 0 = perspective), NOT the main-view
            // pixel metric — so the budget is in shadow texels and actually
            // simplifies distant casters.
            workSelect.lodProjection =
                glm::vec4(float(renderExtent.height), glm::radians(kCameraFovYDegrees),
                          m_lodEnabled ? 1.0f : 0.0f, shadowTexelsPerWorldUnit(packed, ci));
            const uint64_t denseBda =
                m_context->GetBufferDeviceAddress(validator.VerdictBuffer(flight));
            if (denseBda == 0)
                continue;

            auto& resources = m_gpuSceneCascadeFlights[ci][flight];
            if (resources.viewBuffer.empty()) {
                resources.viewBuffer = m_context->CreateBuffer(
                    sizeof(tour::gpu_scene::RasterViewData), smvk::BufferType_Storage,
                    "GPUScene shadow raster RenderView");
                if (!resources.viewBuffer.empty())
                    resources.viewLogical = m_rendergraph->AddExternalBuffer(
                        resources.viewBuffer, "GPUScene shadow raster RenderView");
            }
            if (resources.cullViewBuffer.empty()) {
                resources.cullViewBuffer = m_context->CreateBuffer(
                    sizeof(cullViewData), smvk::BufferType_Storage,
                    "GPUScene shadow cull RenderView");
            }
            const smvk::BufferHandle work = validator.RasterWorkBuffer(flight);
            const uint64_t workBda = validator.RasterWorkAddress(*m_context, flight);
            if (resources.viewBuffer.empty() || resources.viewLogical.empty() ||
                resources.cullViewBuffer.empty() || work.empty() || workBda == 0 ||
                rasterCommands.empty())
                continue;
            if (resources.indirectBacking != rasterCommands) {
                if (!resources.indirectLogical.empty())
                    m_rendergraph->FreeBuffer(resources.indirectLogical);
                resources.indirectLogical = m_rendergraph->AddExternalBuffer(
                    rasterCommands, "GPUScene shadow indirect");
                resources.indirectBacking = rasterCommands;
            }
            if (resources.workBacking != work) {
                if (!resources.workLogical.empty())
                    m_rendergraph->FreeBuffer(resources.workLogical);
                resources.workLogical =
                    m_rendergraph->AddExternalBuffer(work, "GPUScene shadow work");
                resources.workBacking = work;
            }
            if (resources.indirectLogical.empty() || resources.workLogical.empty())
                continue;
            m_context->UploadDataToBuffer(resources.viewBuffer, &packed.raster,
                                          sizeof(packed.raster),
                                          smvk::PipelineStageBit_Vertex,
                                          smvk::AccessFlags::ShaderRead);
            m_context->UploadDataToBuffer(resources.cullViewBuffer, &cullViewData,
                                          sizeof(cullViewData),
                                          smvk::PipelineStageBit_Compute,
                                          smvk::AccessFlags::ShaderRead);
            const uint64_t viewBda = m_context->GetBufferDeviceAddress(resources.viewBuffer);
            const uint64_t cullViewBda =
                m_context->GetBufferDeviceAddress(resources.cullViewBuffer);
            if (!viewBda || !cullViewBda)
                continue;

            // Benchmark statistics: allocate + clear the per-cascade stats sink
            // and point the draw-build at it (submitted triangles + casters).
            static const bool s_statsDiag = [] {
                const char* e = std::getenv("TOURMALINE_SHADOW_CASTERS_DIAG");
                return e && std::atoi(e) != 0;
            }();
            if (s_statsDiag) {
                auto& statsBuf = m_shadowStatsBuffers[ci][flight];
                if (statsBuf.empty())
                    statsBuf = m_context->CreateBuffer(
                        sizeof(tour::gpu_scene::ShadowCasterStats),
                        smvk::BufferType_Storage,
                        "shadow caster stats");
                if (!statsBuf.empty()) {
                    // Read the previous frame's accumulation (before clearing
                    // for this frame's draw-build), then clear.
                    (void)m_context->DownloadDataFromBuffer(
                        statsBuf, &m_shadowStatsLast[ci], sizeof(m_shadowStatsLast[ci]));
                    const tour::gpu_scene::ShadowCasterStats zero{};
                    m_context->UploadDataToBuffer(statsBuf,
                                                  &zero,
                                                  sizeof(zero),
                                                  smvk::PipelineStageBit_Compute,
                                                  smvk::AccessFlags::ShaderWrite);
                    const uint64_t statsBda = m_context->GetBufferDeviceAddress(statsBuf);
                    rasterPush.stats = statsBda;
                    rasterPush.statsEnabled = 1u;
                    workSelect.stats = statsBda;
                    workSelect.statsEnabled = 1u;
                }
            }

            const auto instCullPush = tour::gpu_scene::MakeHierarchyCullPush(
                m_hierarchyExpandedBda, denseBda, cullViewBda, rangesAddress, selection,
                cascadeCandidates, /*shadow=*/true);

            auto& result = gpuCascades[ci];
            result.ready = true;
            result.commands = rasterCommands;
            result.capacity = rasterPush.commandCapacity;
            result.indirectLogical = resources.indirectLogical;
            result.workLogical = resources.workLogical;
            result.viewLogical = resources.viewLogical;
            result.expandedLogical = hierarchy.expandedLogical;
            result.vs = {workBda, m_hierarchyExpandedBda, viewBda, totalRows,
                         rasterPush.commandCapacity};
            attachCascadePose(result.vs);

            const uint32_t groups = (candidates + 63u) / 64u;
            auto& pass = m_rendergraph->AddComputePass("GpuSceneHierarchyShadow");
            smvk::BufferSyncRequest write{};
            write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
            pass.AddBufferHint(result.indirectLogical, write);
            pass.AddBufferHint(result.workLogical, write);
            smvk::BufferSyncRequest read{};
            read.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
            pass.AddBufferHint(result.expandedLogical, read);
            if (cascadeCandidates.rangeCount)
                pass.AddBufferHint(hierarchy.rangesLogical, read);
            GpuSceneHierarchyFrame& shadowFrame =
                m_rendergraph->PassFrameData<GpuSceneHierarchyFrame>(pass);
            shadowFrame.instanceCullProgram = &m_hierarchyInstanceCullProgram;
            shadowFrame.compactPrograms = m_gpuSceneCompactPrograms.data();
            shadowFrame.workPrograms = m_gpuSceneWorkPrograms.data();
            shadowFrame.workScanPrograms = m_gpuSceneWorkScanPrograms.data();
            shadowFrame.rasterProgram = &m_gpuSceneRasterBuildProgram;
            shadowFrame.instanceCullPush = instCullPush;
            shadowFrame.countPush = countPush;
            shadowFrame.prefixPush = prefixPush;
            shadowFrame.scatterPush = scatterPush;
            shadowFrame.workSelect = workSelect;
            shadowFrame.workScatter = workScatter;
            shadowFrame.workBlock = workBlock;
            shadowFrame.workGroups = workGroups;
            shadowFrame.workAdd = workAdd;
            shadowFrame.rasterPush = rasterPush;
            shadowFrame.groups = groups;
            shadowFrame.instanceCount = candidates;
            pass.SetRecordFn(&RecordGpuSceneHierarchy);
            validator.MarkDispatched(flight);
            if (static const bool s_diag = [] {
                    const char* e = std::getenv("TOURMALINE_SHADOW_CASTERS_DIAG");
                    return e && std::atoi(e) != 0;
                }();
                s_diag && m_frameCounter % 60u == 0u) {
                if (ci == 0u)
                    std::fprintf(stderr,
                                 "[ShadowCasters] splits near=%.1f c0=%.1f c1=%.1f c2=%.1f "
                                 "far=%.1f (lambda=%.2f) lodBudget=%.2f lodEnabled=%d fade=%.2f "
                                 "dens0=%.2f dens3=%.2f\n",
                                 m_cascadeSplitsDbg[0],
                                 m_cascadeSplitsDbg[1],
                                 m_cascadeSplitsDbg[2],
                                 m_cascadeSplitsDbg[3],
                                 m_cascadeSplitsDbg[4],
                                 m_cascadeLambda,
                                 m_shadowLodPixelBudget,
                                 m_lodEnabled ? 1 : 0,
                                 m_shadowFadeFraction,
                                 m_cascadeTexelDensity[0],
                                 m_cascadeTexelDensity[3]);
                tour::gpu_scene::ShadowCasterStats stats = m_shadowStatsLast[ci];
                std::fprintf(stderr,
                             "[ShadowCasters] cascade%u casters=%u tris=%u lod:",
                             ci,
                             stats.casterCount,
                             stats.triCount);
                for (uint32_t l = 0; l < 16u; ++l)
                    if (stats.lodHist[l])
                        std::fprintf(stderr, " %u:%u", l, stats.lodHist[l]);
                std::fprintf(stderr, "\n");
            }
        }
    }
}

// recordGpuCascade / hintGpuCascade are now WorldRenderer member/static
// helpers (RecordGpuCascade / HintGpuCascade); the shadow passes call them
// through `this` and no longer capture a local callable.

