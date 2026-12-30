// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// PakWorldLoader — see PakWorldLoader.h. The pak-viewer host's world
// loading (moved out of PakApp.cpp: loading, scene preparation, anims
// and static flags are NOT renderer wiring).

#include "PakWorldLoader.h"

#include "ProjectRuntime.h" // the content session (LoadProjectWorld's resolver lane)

#include <Engine/App/scene_page_streamer.h>
#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/appmanifest.h>        // kCatalogKind* (the resolver's kind byte)
#include <Engine/Asset/cluster_serializer.h> // ListPakScenes (scene discovery)
#include <Engine/Asset/pak.h>
#include <Engine/Graph/world_effects.h> // WorldEffects (the skybox atmosphere override)
#include <Engine/Profile/profile.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/gpu_scene_static.h> // tour::kMaxMeshes (streamer budget)
#include <Engine/Renderer/mesh.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/skybox_asset.h> // ReadSkyboxAsset (the .skybox JSON)
#include <Engine/Utils/texture_loader.h>
#include <Engine/Vfs/vfs.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/trigonometric.hpp>

namespace app {
namespace {

// Pak stem used to resolve baked GI.
std::string StemOf(const std::string& p) {
    const size_t slash = p.find_last_of("/\\");
    const std::string file = (slash == std::string::npos) ? p : p.substr(slash + 1);
    const size_t dot = file.find_last_of('.');
    return (dot == std::string::npos || dot == 0) ? file : file.substr(0, dot);
}

// Explicit override first, followed by the asset's recorded clip references.
void AttachClips(tour::WorldPage& c, app::ProjectRuntime& session) {
    if (c.HasAnimClip())
        return;
    std::vector<std::string> candidates;
    if (const char* env = std::getenv("TOURMALINE_ANIM"))
        candidates.push_back(env);
    // 2) The recorded refs (the cooked asset's explicit animation
    // references — the pak is self-contained: the refs name the
    // embedded blobs the pak_cooker packed).
    for (const std::string& ref : c.m_hierarchy.animClipRefs)
        if (!ref.empty())
            candidates.push_back(ref);
    for (const std::string& path : candidates) {
        const std::string norm = smvk::NormalizeAssetUri(path).Str();
        std::string rErr;
        auto bytes = session.ReadAssetPath(norm.empty() ? path : norm, rErr);
        if (!bytes || bytes->empty())
            continue;
        tour::AnimDoc doc;
        std::string aerr;
        if (!tour::LoadTourAnimText(std::string(bytes->begin(), bytes->end()), doc, aerr)) {
            std::cerr << "[App] anim load failed: " << aerr << " (bind-pose palette)\n";
            return;
        }
        if (doc.clips.empty())
            return;
        // Print BEFORE the move (the log would otherwise report the
        // moved-from clip: '' + 0 tracks).
        std::cerr << "[App] skinning clip attached: '" << doc.clips.front().name << "' ("
                  << doc.clips.front().tracks.size() << " tracks, " << doc.clips.front().duration
                  << " s)\n";
        c.SetAnimClip(std::move(doc.clips.front()));
        return;
    }
}

} // namespace

// The post-load tail SHARED by both entry points (--pak's legacy
// path and --project): anim-clip attach, cooked static flags, the
// resolve/fixup, and the env-gated scene-prep diagnostics. EVERY
// content read resolves through the SESSION (the registry's
// provider union — the host overlay is no longer a content source
// on any runtime path).
void PostLoadTail(tour::World& world, const std::string& pakStem, app::ProjectRuntime& session) {
    // THE SKINNING CLIP: attach to the first cluster carrying a
    // skeleton (ONE for now — the driver's cap).
    {
        SMVK_PROFILE_IO("PakWorld_AttachClips");
        for (auto& clusterPtr : world.pages) {
            tour::WorldPage* c = clusterPtr.get();
            if (!c || !c->hasSkeleton)
                continue;
            AttachClips(*c, session);
            break;
        }
    }
    // STATIC FLAGS come from the COOKED marks now (the pak's
    // staticRoot bits — authored in the editor/cooker, preserved by
    // the serializer). The old flow blanket-marked every non-skinned
    // cluster root static AT RUNTIME — inventing scene metadata the
    // cooker never wrote, which misclassified any genuinely dynamic
    // (runtime-moved) cluster as frozen. The viewer-side freeze now
    // fires ONLY as the loud compat fallback for clusters whose scene
    // blob carried NO static section (pre-v2 paks).
    {
        // Cooked static flags + the node hierarchy resolve/fixup tail.
        SMVK_PROFILE_IO("PakWorld_Fixup");
        // The legacy-static fallback toggle: pre-section paks FAIL by
        // default (recook); TOURMALINE_LEGACY_STATIC_FALLBACK=1 opts into
        // the viewer-side freeze + on-load BVH rebuild.
        if (const char* lsf = std::getenv("TOURMALINE_LEGACY_STATIC_FALLBACK"))
            world.legacyStaticFallback = std::atoi(lsf) != 0;
        // Resolve the source looks before folding pages. Rebuilding the
        // merged world (including additive load/removal) must keep the sky.
        const auto resolveSky = [&](tour::SceneEnv& look) {
            if (look.skyboxUri.empty() || look.skyboxAtmosphere)
                return;
            std::string why;
            auto bytes = session.ReadAssetByPath(smvk::kCatalogKindSkybox, look.skyboxUri, why);
            if (!bytes || bytes->empty()) {
                std::cerr << "[App] skybox '" << look.skyboxUri << "' unresolved: " << why << "\n";
                return;
            }
            try {
                auto sky = tour::ReadSkyboxAsset(nlohmann::json::parse(*bytes));
                sky.environment.skyboxUri = look.skyboxUri;
                sky.environment.skyboxAtmosphere = sky.atmosphere;
                sky.environment.zonePriority = look.zonePriority;
                look = std::move(sky.environment);
            } catch (const std::exception& ex) {
                std::cerr << "[App] skybox '" << look.skyboxUri
                          << "' failed to parse: " << ex.what() << "\n";
            }
        };
        for (auto& page : world.pages) {
            if (!page)
                continue;
            auto& scene = page->m_hierarchy;
            resolveSky(scene.environment);
            resolveSky(scene.defaultEnvironment);
            for (auto& row : scene.tables.envs)
                resolveSky(row.environment);
        }
        ApplyCookedStaticFlags(world, pakStem);
        world.ResolveAndFixup_pages();
    }
    if (std::getenv("TOURMALINE_KD")) {
        int n = 0;
        for (const ::tour::MeshRow& row : world.m_hierarchy.tables.meshes) {
            const uint32_t node = row.node;
            const uint32_t meshIdx = row.mesh;
            if (meshIdx >= world.meshLocations.size())
                continue;
            tour::WorldPage* cl = world.meshLocations[meshIdx].cluster;
            if (!cl || !cl->hasSkeleton)
                continue;
            const glm::mat4& g = world.m_hierarchy.globalTransform[node];
            std::cerr << "[KD] merged meshNode=" << node << " t=(" << g[3].x << "," << g[3].y << ","
                      << g[3].z << ") sc=(" << glm::length(glm::vec3(g[0])) << ","
                      << glm::length(glm::vec3(g[1])) << "," << glm::length(glm::vec3(g[2]))
                      << ")\n";
            if (++n > 8)
                break;
        }
        std::cerr << "[KD] skinned draw nodes: " << n << "\n";
    }
}

// STATIC-FLAG APPLICATION (public seam: PakHostTests drives it on
// hand-built value worlds — the loader's decision logic without the
// pak/GPU plumbing). Cooked detection is SECTION PRESENCE
// (::tour::TransformHierarchy::staticRootsSerialized — set by the cluster deserializer when
// the scene blob carried the trailing static section), NEVER
// any_of(staticRoot): a serialized ALL-ZERO array is authored
// all-dynamic data and must be honored — the any_of form misread
// exactly that as a legacy pak and re-invented the viewer-side freeze
// (the blanket marking this pipeline removed). The fallback stays for
// genuinely legacy clusters (a pre-v2 blob / hand-built scene) and is
// loud; skinned clusters never freeze (the animation driver owns
// their transforms).
void ApplyCookedStaticFlags(tour::World& world, const std::string& pakName) {
    for (auto& clusterPtr : world.pages) {
        tour::WorldPage* c = clusterPtr.get();
        if (!c || c->m_hierarchy.hierarchy.empty())
            continue;
        if (c->hasSkeleton)
            continue; // skinned clusters stay dynamic (the anim driver) —
                      // never GPU-scene-owned, so no static-cull BVH needed
        // LEGACY-STATIC FALLBACK (the opt-in toggle): force the viewer-side
        // freeze (mark every node static) so a scene with no authored
        // static marking still engages the GPU-scene path — the meshes need
        // the Static flag to be admitted. This is the testing lever to put
        // large static scenes on the GPU-driven culling + seed-history
        // chain without a recook.
        if (world.legacyStaticFallback) {
            std::cerr << "[App] cluster '" << pakName
                      << "' (legacyStaticFallback) freezing its roots viewer-side"
                         " to engage the GPU-scene path\n";
            ::tour::MarkSubtreeStatic(c->m_hierarchy, 0);
            continue;
        }
        // STRICT COOKED-BVH GATE (fail on open): a non-skinned pak WITHOUT
        // the static-cull BVH section (pre-section OR pre-BVH-section) has
        // no baked static culling, so no mesh ever carries the Static flag
        // and GPU-scene admission never engages.
        if (!c->hasBvh()) {
            std::fprintf(stderr,
                         "[App] FATAL: cluster '%s' has no cooked static-cull BVH "
                         "(pre-section/legacy pak); recook the pak, or launch with "
                         "TOURMALINE_LEGACY_STATIC_FALLBACK=1 to freeze roots "
                         "viewer-side.\n",
                         pakName.c_str());
            std::abort();
        }
        // A cooked (new) pak honors the serialized static section verbatim
        // (all-zero == authored all-dynamic).
        if (c->m_hierarchy.staticRootsSerialized)
            continue;
        // Skew: BVH section present but static section missing — freeze for
        // safety (the meshes otherwise carry no static marking).
        std::cerr << "[App] cluster '" << pakName
                  << "' carries no serialized static section (a legacy pak);"
                     " freezing its roots viewer-side — recook for authored"
                     " static flags\n";
        ::tour::MarkSubtreeStatic(c->m_hierarchy, 0);
    }
}

tour::LinearPtr<tour::World> LoadPakWorld(PakPreload pre,
                                          int sceneIndex,
                                          smvk::ResourceManager& ctx,
                                          smvk::OverlayVfs& contentVfs,
                                          tour::TextureStreamer* sceneStreamer,
                                          app::ProjectRuntime& session,
                                          size_t nodeBudget,
                                          const tour::GeometryBudget& geometry) {
    // Optick: the synchronous scene-load path (startup / scene-switch
    // latency, not steady frame cost) — stage scopes below.
    SMVK_PROFILE_IO("PakWorld_Load");
    if (!pre.backend) {
        std::cerr << "[App] pak preload failed: " << pre.error << "\n";
        return nullptr;
    }
    std::cerr << "[App] loading pak '" << pre.scenePak << "'\n";
    const tour::PakReader& reader = pre.backend->Reader();
    std::cerr << "[App] pak parsed (" << reader.EntryCount() << " entries)\n";
    // Scene discovery: list, default to index 0.
    std::string lerr;
    auto scenes = [&] {
        SMVK_PROFILE_IO("PakWorld_DiscoverScenes");
        return smvk::ListPakScenes(reader, &lerr);
    }();
    SMVK_PROFILE_TAG("scenes", scenes.size());
    if (scenes.empty()) {
        // Terrain-only pak (no scenes, Terrain blobs present): an empty
        // world carrying just the harvested terrain. The renderer bakes
        // G-blocks from it; the camera needs explicit TOURMALINE_CAM_*
        // pins (empty-scene framing has no bounds to fit).
        if (!reader.BlobsOfKind(tour::PakAssetKind::Terrain).empty()) {
            std::cerr << "[App] no scenes: terrain-only pak, loading "
                         "terrain without a scene\n";
            auto world = tour::MakeProcess<tour::World>();
            world->ConfigureSceneNodeBudget(nodeBudget);
            std::string terrErr;
            if (!world->LoadTerrainFromPak(reader, terrErr, pre.image)) {
                std::cerr << "[App] terrain harvest failed: " << terrErr << "\n";
                return nullptr;
            }
            world->ResolveAndFixup_pages();
            if (!session.AdoptPakBackend(pre.scenePak, pre.backend)) {
                std::cerr << "[App] unknown terrain provider '" << pre.scenePak << "'\n";
                return nullptr;
            }
            contentVfs.Mount(pre.backend, 10, pre.scenePak);
            return world;
        }
        std::cerr << "[App] no loadable scenes: " << lerr << "\n";
        return nullptr;
    }
    for (size_t i = 0; i < scenes.size(); ++i)
        std::cerr << "[App]   scene[" << i << "] '" << scenes[i].name
                  << "' nodes=" << scenes[i].nodes << "\n";
    if (sceneIndex < 0 || size_t(sceneIndex) >= scenes.size()) {
        std::cerr << "[App] scene index " << sceneIndex << " out of range (" << scenes.size()
                  << " scenes)\n";
        return nullptr;
    }
    std::cerr << "[App] loading entry scene[" << sceneIndex << "] '"
              << scenes[size_t(sceneIndex)].name << "' (" << scenes.size()
              << " scene(s) total)...\n";
    auto world = tour::MakeProcess<tour::World>();
    world->ConfigureSceneNodeBudget(nodeBudget);
    // The WORLD MANIFEST (the fixed-size scene-list table): the camera-driven
    // page streamer indexes it by OFFSET (each row's AABB is the distance
    // check input). Read once into a directly-addressable view (borrowed
    // bytes — no std::vector/string copy).
    std::string wmErr;
    const std::optional<tour::WorldManifestView> manifestOpt =
        tour::ReadWorldManifest(reader, &wmErr);
    const tour::WorldManifestView manifest = manifestOpt.value_or(tour::WorldManifestView{});
    std::cerr << "[App] world manifest: " << manifest.sceneCount << " scene(s)"
              << (wmErr.empty() ? "" : " (" + wmErr + ")") << "\n";
    {
        // ENTRYPOINT: load the entry scene synchronously (the world goes
        // live), and DEFER the remaining pages to the camera-driven page
        // streamer. A partitioned-family world ships one scene per bounded
        // cluster; the streamer loads the rest by camera distance.
        SMVK_PROFILE_IO("PakWorld_LoadPage");
        try {
            world->LoadPageFromPak(ctx, reader, uint32_t(sceneIndex), sceneStreamer, pre.image);
        } catch (const std::exception& e) {
            // DeserializeCluster drains its own staged uploads on failure;
            // drain anything queued since, then fail the load.
            std::cerr << "[App] pak load failed: " << e.what() << "\n";
            ctx.WaitForUploads();
            return nullptr;
        }
    }
    // Arm the camera-driven page streamer (only a manifest-carrying pak
    // streams — a pre-manifest cook keeps the entry-only shape). The
    // streamer owns a SHARED reference to the backend so its reader stays
    // alive for the session (a bare reader reference dangles once this
    // function returns).
    if (manifest.sceneCount > 1 && !tour::HasIndependentWorlds(reader)) {
        auto streamer = std::make_shared<tour::ScenePageStreamer>(*world,
                                                                  pre.backend,
                                                                  ctx,
                                                                  sceneStreamer,
                                                                  nullptr,
                                                                  manifest,
                                                                  uint32_t(sceneIndex),
                                                                  pre.cameraPos,
                                                                  pre.viewDir);
        ConfigurePageStreamer(*streamer,
                              geometry,
                              smvk::staticVertexFmtHeap.m_staticVertexBlock.Capacity(),
                              uint32_t(world->meshLocations.size()),
                              tour::kMaxMeshes,
                              std::cerr);
        world->SetPageStreamer(std::move(streamer));
    }
    std::cerr << "[App] entry scene loaded (" << (scenes.size() - 1)
              << " page(s) deferred to the camera streamer)\n";
    // Mount the pak backend into the overlay (the world-source
    // protocol role: the engine hands the callback a vfs, hosts
    // mount their paks) AND ADOPT it into the session's registry —
    // the shared-image lane. The anim resolution + every later
    // read ride the session's provider selection; the overlay is
    // no longer a content source on any runtime path.
    if (!session.AdoptPakBackend(pre.scenePak, pre.backend)) {
        std::cerr << "[App] unknown scene provider '" << pre.scenePak << "'\n";
        return nullptr;
    }
    contentVfs.Mount(pre.backend, 10, pre.scenePak);
    PostLoadTail(*world, StemOf(pre.scenePak), session);
    // Prespecified baked placement instancers: the authored PointInstancer
    // clouds the cook embedded as BakedPlacement blobs. The renderer
    // auto-loads them; no per-app placement wiring.
    world->LoadBakedPlacements(reader);
    return world;
}

// Prefer terrain packaged with the entry. A detached heightfield may be
// inferred only if there is exactly one candidate. Never pick by mount order.
std::optional<size_t> SelectTerrainPak(std::span<const TerrainProvider> providers,
                                       size_t entry,
                                       std::string_view requested) {
    std::optional<size_t> selected;
    if (entry >= providers.size())
        throw std::invalid_argument("invalid entry provider");
    if (requested.empty() && providers[entry].hasTerrain)
        return entry;
    for (size_t i = 0; i < providers.size(); ++i) {
        const auto& p = providers[i];
        if (!requested.empty()) {
            if (p.name != requested &&
                std::filesystem::path(p.name).filename().generic_string() != requested)
                continue;
            if (!p.hasTerrain)
                throw std::invalid_argument("no terrain in " + std::string(p.name));
        } else if (!p.hasTerrain)
            continue;
        if (selected)
            throw std::invalid_argument(
                "ambiguous terrain providers, specify a unique --terrain-pak");
        selected = i;
    }
    if (!requested.empty() && !selected)
        throw std::invalid_argument("terrain provider not mounted: " + std::string(requested));
    if (providers[entry].hasTerrain && selected != entry)
        throw std::invalid_argument("cannot override terrain embedded in the entry pak");
    return selected;
}

tour::LinearPtr<tour::World> LoadProjectWorld(std::vector<PakPreload> preloads,
                                              size_t entryPakIndex,
                                              const std::string& entrySceneName,
                                              smvk::ResourceManager& ctx,
                                              smvk::OverlayVfs& contentVfs,
                                              tour::TextureStreamer* sceneStreamer,
                                              app::ProjectRuntime* session,
                                              size_t nodeBudget,
                                              const tour::GeometryBudget& geometry,
                                              std::string_view terrainPak) {
    SMVK_PROFILE_IO("ProjectWorld_Load");
    // EVERY listed pak must have preloaded clean — one missing or
    // corrupt archive fails the launch, NAMED, before anything loads
    // (never an unrelated fallback scene).
    for (const PakPreload& p : preloads) {
        if (!p.backend) {
            std::cerr << "[App] project pak failed: " << p.scenePak << " (" << p.error << ")\n";
            return nullptr;
        }
    }
    if (entryPakIndex >= preloads.size()) {
        std::cerr << "[App] project entry pak index out of range\n";
        return nullptr;
    }
    std::optional<size_t> terrainIndex;
    try {
        std::vector<TerrainProvider> providers;
        for (const auto& p : preloads)
            providers.push_back(
                {p.scenePak,
                 !p.backend->Reader().BlobsOfKind(tour::PakAssetKind::Terrain).empty()});
        terrainIndex = SelectTerrainPak(providers, entryPakIndex, terrainPak);
    } catch (const std::exception& e) {
        std::cerr << "[App] terrain selection failed: " << e.what() << "\n";
        return nullptr;
    }
    // Mount ALL the backends FIRST (manifest order) — BEFORE the
    // cluster load — into the overlay (the loose/legacy anim lane
    // still reads there) AND, when the launch carries a session,
    // ADOPT them into its registry: the shared-image lane — every
    // later byte read (the entry load's cross-pak resolver below,
    // the audio element's sound decodes, game ReadAsset calls)
    // serves through the same images + the same provider selection.
    for (const PakPreload& p : preloads) {
        if (session && !session->AdoptPakBackend(p.scenePak, p.backend)) {
            std::cerr << "[App] unknown project provider '" << p.scenePak << "'\n";
            return nullptr;
        }
        contentVfs.Mount(p.backend, 10, p.scenePak);
    }

    const PakPreload& entry = preloads[entryPakIndex];
    const tour::PakReader& reader = entry.backend->Reader();
    std::cerr << "[App] project: entry pak '" << entry.scenePak << "' (" << reader.EntryCount()
              << " entries, " << preloads.size() << " pak(s) mounted)\n";
    // Resolve the entry scene BY IDENTITY: the manifest's scene name
    // against the pak's scene list — never index 0 by default, never
    // a fallback (a name mismatch is a build/runtime version skew
    // and fails loudly).
    std::string lerr;
    const std::vector<smvk::PakSceneInfo> scenes = smvk::ListPakScenes(reader, &lerr);
    if (scenes.empty()) {
        std::cerr << "[App] project: the entry pak carries no scenes: " << lerr << "\n";
        return nullptr;
    }
    size_t entryIdx = scenes.size();
    for (size_t i = 0; i < scenes.size(); ++i)
        if (scenes[i].name == entrySceneName) {
            entryIdx = i;
            break;
        }
    if (entryIdx == scenes.size()) {
        std::cerr << "[App] project: the entry scene '" << entrySceneName
                  << "' is not in the entry pak (scenes:";
        for (const smvk::PakSceneInfo& s : scenes)
            std::cerr << " '" << (s.name.empty() ? "<unnamed>" : s.name) << "'";
        std::cerr << ") — recook the project\n";
        return nullptr;
    }
    std::cerr << "[App] project: loading entry scene[" << entryIdx << "] '" << scenes[entryIdx].name
              << "'\n";

    // The cross-pak texture resolver (DeserializeCluster's external
    // hook): a material URI with no blob in the entry pak is served
    // from whatever provider carries its logical path — through the
    // SESSION's registry (the ONE resolution authority: an override
    // serving the path wins here exactly as it wins for the
    // compiled-id form — the convergence contract; the overlay is
    // no longer a content source on any runtime path). The bytes
    // are the embedded .ktx2, the standard parallel loader decodes
    // + uploads, and the texture registers on the cluster under
    // its original URI. v1 note: the cross-pak path takes the
    // DEFAULT sampler (the pak-served path's payload filters stay
    // with the owning pak's own loads).
    tour::DistrictTextureReader readTexture = [session](const std::string& uri) {
        const std::string norm = smvk::NormalizeAssetUri(uri).Str();
        std::string err;
        auto bytes =
            session->ReadAssetByPath(smvk::kCatalogKindTexture, norm.empty() ? uri : norm, err);
        if (!bytes || bytes->empty())
            std::cerr << "[App] cross-pak texture unresolved: " << uri << "\n";
        return bytes;
    };
    smvk::ExternalTextureResolver resolver =
        [&ctx, &readTexture](tour::WorldPage& c, const std::string& uri) -> smvk::TextureHandle {
        auto bytes = readTexture(uri);
        if (!bytes || bytes->empty())
            return {};
        std::vector<smvk::KtxMemoryJob> jobs;
        jobs.push_back(smvk::KtxMemoryJob{0, bytes->data(), bytes->size(), uri});
        smvk::ParallelTextureStats stats;
        auto holders = smvk::LoadKtxTexturesParallelMemory(ctx, jobs, {}, &stats);
        const auto it = holders.find(0);
        if (it == holders.end()) {
            std::cerr << "[App] cross-pak texture decode failed: " << uri << "\n";
            return {};
        }
        const smvk::TextureHandle th = it->second;
        c.textures.create(std::move(it->second));
        c.RegisterTextureUri(uri, th);
        return th;
    };

    auto world = tour::MakeProcess<tour::World>();
    world->ConfigureSceneNodeBudget(nodeBudget);
    // The WORLD MANIFEST (the fixed-size scene-list table): the camera-driven
    // page streamer indexes it by OFFSET (each row's AABB is the distance
    // check input). Read once into a directly-addressable view (borrowed
    // bytes — no std::vector/string copy).
    std::string wmErr;
    const std::optional<tour::WorldManifestView> manifestOpt =
        tour::ReadWorldManifest(reader, &wmErr);
    const tour::WorldManifestView manifest = manifestOpt.value_or(tour::WorldManifestView{});
    std::cerr << "[App] project: world manifest: " << manifest.sceneCount << " scene(s)"
              << (wmErr.empty() ? "" : " (" + wmErr + ")") << "\n";
    {
        SMVK_PROFILE_IO("ProjectWorld_LoadPage");
        try {
            if (terrainIndex && *terrainIndex != entryPakIndex) {
                const auto& p = preloads[*terrainIndex];
                std::string error;
                if (!world->LoadTerrainFromPak(p.backend->Reader(), error, p.image))
                    throw std::runtime_error("invalid terrain in " + p.scenePak + ": " + error);
                std::cerr << "[App] terrain from '" << p.scenePak << "'\n";
            }
            // ENTRYPOINT: load the ENTRY scene synchronously (the world
            // goes live) and DEFER the partitioned-family part scenes to
            // the camera-driven page streamer. Each scene is one cluster;
            // the streamer loads the parts by camera distance and
            // PostLoadTail's ResolveAndFixup_pages folds them in.
            world->LoadPageFromPak(
                ctx, reader, uint32_t(entryIdx), sceneStreamer, entry.image, &resolver);
        } catch (const std::exception& e) {
            std::cerr << "[App] project pak load failed: " << e.what() << "\n";
            ctx.WaitForUploads();
            return nullptr;
        }
    }
    // Arm the camera-driven page streamer (manifest-carrying paks only).
    // The streamer owns a SHARED reference to the backend so its reader
    // (and the manifest view's borrowed payload span) stay alive.
    if (manifest.sceneCount > 1 && !tour::HasIndependentWorlds(reader)) {
        auto streamer = std::make_shared<tour::ScenePageStreamer>(*world,
                                                                  entry.backend,
                                                                  ctx,
                                                                  sceneStreamer,
                                                                  readTexture,
                                                                  manifest,
                                                                  uint32_t(entryIdx),
                                                                  entry.cameraPos,
                                                                  entry.viewDir);
        ConfigurePageStreamer(*streamer,
                              geometry,
                              smvk::staticVertexFmtHeap.m_staticVertexBlock.Capacity(),
                              uint32_t(world->meshLocations.size()),
                              tour::kMaxMeshes,
                              std::cerr);
        world->SetPageStreamer(std::move(streamer));
    }
    std::cerr << "[App] project entry scene loaded (" << (scenes.size() - 1)
              << " page(s) deferred to the camera streamer)\n";
    PostLoadTail(*world, StemOf(entry.scenePak), *session);
    return world;
}

} // namespace app
