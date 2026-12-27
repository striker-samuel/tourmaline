// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// pak.exe: offline ARTIFACT -> .pak cooker that works exclusively on the
// VFS and needs NO GPU (offline-mode ::tour::WorldPage, see ::tour::WorldPage::SetOfflineMode).
// The COOK-SPLIT (the clean separation): the cook inputs are the
// ALREADY-PROCESSED .geometry artifacts (import.exe / the MeshImporter /
// the editor's open-drop produce them - glTF is IMPORT-ONLY, never a
// cook input; see source_import/asset_export.h; the raw import lives in
// tools/import, ONE place).
//
//   pak.exe <vfs_path> <artifact...> [--options]
// pak.exe — the PACK step (pure assemble: serialize + embed + verify).
// Bakes live in cook.exe (artifact transforms, lightmaps, cubemaps,
// convex volumes) and GiBaker.exe (world octree, tuning bakes); pak
// runs NONE of them. Positional grammar:
//
//   pak.exe <vfs_path> <artifact...> --out-pak <host path>
//       [--tour <scene.tour>] [--verify on|off] [--dump-pak <pak path>]
//       [--dump-manifest on|off] [--dump-node <id> ...]
//       [--meshopt on|off] [--overdraw 1.05] [--auto-ktx on|off]
//       [--compress on|off] [--lz4-accel 1]
//       [--sun-azimuth 30 --sun-elevation 55 --sun-intensity 10000
//        --sky-intensity 600 --sun-color 1,0.95,0.9]
//       [--gi-probe <name> ...] [--terrain <dir>] [--level <name>]
//       [--content-set <vfs path> ...] [--exclude-vfs <vfs path> ...]
//
// --content-set (the recipe build's ASSET-ONLY pak): embed the listed
// VFS paths directly as Texture blobs — no scene, no clusters; the
// shared-texture pak other paks' materials resolve through the mounted
// backends. --exclude-vfs (the ownership table): VFS texture paths a
// DEPENDENCY pak owns — the serializer skips them, the materials keep
// their refs, the runtime resolves cross-pak.
//
// Inputs: ALREADY-PROCESSED .geometry artifacts (import.exe derives
// them; cook.exe bakes + stamps <stem>.cooked — pak refuses
// uncooked/stale inputs) + the LOOSE bake files the cookers wrote
// (gi/*.sggi + *.givolume, gi/cubemaps/<base>[_N].ktx2 + .cubemanifest),
// discovered by stable stem and embedded as Texture blobs. The tour,
// when given, replays read-only for serialization (no synthesis —
// WorldSun/env seeding moved to the cook); --level packs the scene +
// baked data into one levels/<name>.level blob.
//
// For bake-transport details see tools/cook (cubemap/lightmap/gi-volume
// stages) and tools/gi_baker (world octree).
//
//
// In artifact mode, reads a derived .geometry file and its dependencies
// through an OverlayVfs with a LooseBackend over --content-dir (the same
// lookup rules as the runtime). In tour mode, replays an editor scene
// definition. Both paths cook geometry and write a pak with embedded
// textures and metadata. There is intentionally no external pak manifest:
// --dump-manifest reads the data back through ::tour::PakReader and prints it to
// stdout, so the report cannot drift from the written bytes.

#include <Engine/Utils/staged_output.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <volk.h> // VkFormat enums (the --cubemap KTX2 encode)

#include "ktx.h"

#include "pak_tool.h"
#include "terrain_cook.h"
#include <Engine/App/SettingsRegistry.h>
#include <Engine/App/static_merge.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/audiograph.h>
#include <Engine/Asset/bake_asset.h> // bake-asset identity (bake GUIDs)
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/level.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/meshlet.h>
#include <Engine/Asset/navmesh.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/shape_asset.h>
#include <Engine/Asset/spriteset.h>
#include <Engine/Asset/state_machine.h>
#include <Engine/Asset/tour.h>
#include <Engine/GI/bake.h>
#include <Engine/GI/bake_inputs.h> // the invalidation model (the pak gate)
#include <Engine/GI/cubemap_volume.h>
#include <Engine/GI/ddgi_page.h>
#include <Engine/GI/lightmap.h>
#include <Engine/Particles/effect_plan.h>
#include <Engine/Renderer/cubemap.h>
#include <Engine/Renderer/cubemap_placement.h>
#include <Engine/Renderer/cubemap_prefilter.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/skybox_asset.h>
#include <Engine/Utils/shader_library.h> // DetectBytecode (the --shaders pack gate)
#include <Engine/Utils/thread_pool.h>
#include <Engine/Vfs/vfs.h>
#include <Engine/WorldPartition/env_tile_pak.h>
#include <Engine/WorldPartition/map_text.h>
#include <Engine/WorldPartition/map_tile_pak.h>
#include <artifact_cache/artifact_cache.h>
#include <artifact_cache/store_adapter.h>
#include <meshoptimizer.h>
#include <source_import/asset_export.h> // materialAsset replay (tour cooks)
#include <source_import/gltf.h>
#include <tool_log.h>

namespace paktool {

struct Args {
    std::string contentDir = "content";
    // POSITIONAL CLI (pak.exe <vfs_path> <artifact...> [--options]):
    // argv[1] = the VFS content root (was --content-dir), argv[2..]
    // until the first --option = the ALREADY-PROCESSED artifact list
    // (.geometry files - import.exe/the editor's MeshImporter
    // produces them; raw glTF NEVER cooks here). inVfsList holds the
    // artifacts; inVfs keeps the IDENTITY (the first artifact, or the
    // tour's root reference) for the logs/bake stems.
    std::vector<std::string> inVfsList;
    std::string inVfs; // the primary identity (first artifact / tour ref)
    std::string outPak;
    // .tour replay (editor scene overlay): applied to the offline cluster
    // right after import, before collapse/LOD/bake/serialize. CLI flags
    // win over tour cook defaults (tracked via explicitSet).
    std::string tour;
    std::vector<WorldInput> worlds; // independent scenes, mutually exclusive with tour
    std::string mapFile;
    std::unordered_set<std::string> explicitSet;
    bool meshopt = true;
    float overdraw = 1.05f;
    bool dumpManifest = false; // print pak contents to stdout (pak-sourced)
    bool verify = true;        // re-open the written pak with ::tour::PakReader (self-check)
    // SKIP the loose VFS bake-file discovery (-1 = the tour's
    // exportSettings node decides; 0/1 = CLI-pinned). On = the pak
    // embeds ONLY the scene's own content (meshes/materials/textures,
    // blobs by path) — no gi/ cubemap manifests + KTX rows, no .sggi,
    // no .givolumemanifest + .givolume rows, no bindings (see ::tour::SceneExportSettings).
    int ignoreVfs = -1;
    // KTX auto-convert (on by default): non-KTX sources transcode
    // in-process (stb decode + libktx write, `.ktx2` sidecar cached next
    // to the source). Off restores warn-and-skip for non-KTX payloads.
    bool autoKtx = true;
    // Per-blob LZ4 compression (default on: only stores when it shrinks).
    bool compress = true;
    int lz4Accel = 1;         // 1 = best ratio, higher = faster
    float sunAzimuth = 30.0f; // mirrors the runtime environment defaults
    float sunElevation = 55.0f;
    float sunIntensity = 10000.0f;
    // ::tour::World-sun color (linear RGB): with the angles/intensity above it IS
    // the cooked world sun — the bake env AND the pak runtime sun (a
    // directional is synthesized from it when the cluster has none).
    glm::vec3 sunColor{1.0f, 0.95f, 0.90f};
    // Analytic sky IBL baked into the lightmap on open-sky rays
    // (gradient only, no sun disc). Default mirrors the runtime
    // EnvironmentSettings so covered pixels match the sky fallback
    // pixels see. 0 = sky-less field (old behavior).
    float skyIntensity = 600.0f;
    // Probe-volume bake files this pak's scenes sample (repeatable):
    // registers gi/<name>.sggi names into the clusters (bake the matching
    // volumes with GiBaker --out). ::tour::config::Runtime resolves by name.
    std::vector<std::string> giProbes;
    std::string ddgiPages; // explicit GPU bake directory containing ddgimanifest
    // ---- the multi-pak content-set surface (the recipe build) ----
    // VFS paths to embed directly as Texture-kind blobs (an ASSET-ONLY
    // pak: no scene, no clusters — e.g. shared textures another pak's
    // materials resolve cross-pak through the mounted backends).
    // Source images (.png/.jpg/...) transcode to KTX2 sRGB (authored
    // color content); .ktx2 + text manifests embed verbatim.
    std::vector<std::string> contentSet;
    // VFS texture paths this pak must NOT embed (owned by a
    // DEPENDENCY pak — the resolved plan's ownership table): the
    // serializer skips them, the materials keep their refs, the
    // runtime resolves cross-pak. Empty = embed everything (the
    // single-pak default, byte-identical).
    std::vector<std::string> excludeVfsPaths;
    // The SOUND-ID map (the recipe build's [ids] table slice):
    // authored sound assetPath -> stable 0x4xxx content id, stamped
    // into the cooked scene's audio section. EMPTY = a bare,
    // non-project cook (referenced sounds serialize 0 = unresolved,
    // one loud warning each); NON-EMPTY with an unresolved
    // referenced path FAILS the cook (never silently omit).
    std::vector<std::pair<std::string, uint64_t>> soundIds;
    // The project's NODE SCHEMAS (--schema <file>, repeatable):
    // cooked into the pak's "#schemas" registry blob (the schema
    // LAYOUTS the scene's v19 schema-association rows decode
    // against — Engine/Scene/node_schema.h).
    std::vector<std::string> schemaFiles;
    // Read-only inspection: open an existing pak and print its manifest
    // (meshes + lmChunk, materials + texture URIs, textures). No cooking.
    std::string dumpPak;
    // Scene pinpoint: with --dump-pak, restrict the scene print to these
    // node ids (repeatable) and include their local translation.
    std::vector<uint32_t> dumpNodes;
    // Tiled terrain source dir (host path with terrain.meta +
    // h_XX_ZZ.png + m_XX_ZZ.png; see Rendergraph/terrain_meta.h).
    // Terrain blobs ride the same pak (or a terrain-only pak with no
    // artifacts/tour); empty = no terrain.
    std::string terrainDir;
    // SHADER PACK mode (the engine-owned engine-shaders.pak): a
    // host directory whose recursive *.spv files embed VERBATIM as
    // Shader-kind blobs, keyed "content/shaders/<relative>" (the
    // path strings every consumer already uses). Every file's
    // SPIR-V magic is validated — a corrupt/truncated blob fails
    // the pack, never ships. The declared compiled-output list is
    // the CMake layer's (CompileShaders.cmake writes it); this
    // flag just packages a tree.
    std::string shaderDir;
    // The DECLARED-LIST form (the build's authoritative compiled-
    // output list, one HOST path per line): packs EXACTLY these
    // files (a stale .spv left in an old build tree by a retired
    // variant never ships), keyed "content/shaders/<basename>".
    std::string shaderList;
    // LEVEL blob (the exploration spike; see Engine/Asset/level.h):
    // when set, ONE composite levels/<name>.level blob packs the
    // scene payload + the baked data blobs this pak carries (the
    // cubemap set manifest + KTX2 rows, the GI payloads). The LEVEL
    // — not the scene stem — owns the data. Empty = no level blob.
    std::string levelName;
    // Editor registry root (optional acceleration, NEVER a
    // precondition): when set, the pack consults + feeds the artifact
    // registry there — texture transcodes copy hash-validated payloads
    // from the registry on hit and stage fresh ones on miss.
    // Absent/broken registry = plain processing, unchanged output.
    std::string registryDir;
};

// Bake/pak sun+sky source of record (see tour::SceneEnv): the scene's
// LUX-NATIVE env block when the tour carried one (the editor always writes env.default.*), else the
// CLI sun defaults (bare cooks). Every stage — the synthesized WorldSun, the lightmap / cubemap /
// GI-volume bakes — reads this, so ONE authored sun/sky drives the editor viewport, the bakes and
// the pak.
struct BakeEnv {
    float sunAzimuth = 30.0f, sunElevation = 55.0f;
    float sunIntensity = 10000.0f, skyIntensity = 600.0f;
    glm::vec3 sunColor{1.0f, 0.95f, 0.90f};
};
BakeEnv EnvForBake(const tour::WorldPage& c, const Args& args) {
    BakeEnv e{};
    if (c.m_hierarchy.envAuthored) {
        const tour::SceneEnv& se = c.m_hierarchy.environment;
        e.sunAzimuth = se.sunAzimuth;
        e.sunElevation = se.sunElevation;
        e.sunIntensity = se.sunIntensity;
        e.skyIntensity = se.skyIntensity;
        e.sunColor = se.sunColor;
    } else {
        e.sunAzimuth = args.sunAzimuth;
        e.sunElevation = args.sunElevation;
        e.sunIntensity = args.sunIntensity;
        e.skyIntensity = args.skyIntensity;
        e.sunColor = args.sunColor;
    }
    return e;
}

// ::tour::World sun: the pak's first directional is the runtime sun (the ::tour::App
// seeds its env from it, first-wins). Pages that already carry one
// (imported KHR punctual or tour-created/edited) are untouched; sunless
// scenes get a "WorldSun" node synthesized from the ENV BLOCK (see
// EnvForBake — one authored sun everywhere) so the editor's environment
// settings travel pak -> ::tour::App. STATIC by design: the bake harvest
// (::tour::CollectStaticBakeLights) picks up static lights only, so the
// bake-time sun rides the in-pak bakes (convex volumes); the runtime
// still renders it as the analytic/CSM sun (static directionals are
// exempt from the bake-only rule), so nothing double-counts.
bool EnsureWorldSun(tour::WorldPage& cluster, const BakeEnv& be) {
    bool hasDir = false;
    cluster.lights.forEachHandle([&](tour::WorldPageLightHandle h) {
        if (const ::tour::SceneLight* l = cluster.lights.get(h))
            if (l->type == ::tour::SceneLight::Type::Directional)
                hasDir = true;
    });
    if (hasDir || cluster.m_hierarchy.hierarchy.empty())
        return false;
    // toSun from compass azimuth (0 = +Z) + elevation — the same formula
    // as EnvironmentSettings::SunDirectionToSun (unit by construction).
    const float az = be.sunAzimuth * 0.01745329252f;
    const float el = be.sunElevation * 0.01745329252f;
    const float ce = std::cos(el);
    const glm::vec3 toSun{std::sin(az) * ce, std::sin(el), std::cos(az) * ce};
    // Node frame: the aim reads G*(0,0,-1) in EVERY coordFix mode
    // (GltfPunctualAimAxis; raw locals, the basis rides the chain top),
    // so local -Z maps to the emission direction -toSun — local +Z =
    // toSun (orthonormal basis, det +1). Under the conjugated Sponza
    // root the plain +Z read flips (az/el inverted on the seed — the
    // verify cook caught it); parent under the SCENE root (addNode -1)
    // instead, whose global frame is the raw identity, so the -Z read
    // is exact and the ::tour::App decode matches this construction 1:1.
    const glm::vec3 z = toSun;
    glm::vec3 up(0.0f, 1.0f, 0.0f);
    const float facing = glm::dot(z, up);
    if (facing > 0.999f || facing < -0.999f)
        up = glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 x = glm::normalize(glm::cross(up, z));
    const glm::vec3 y = glm::cross(z, x);
    glm::mat4 m(1.0f);
    m[0] = glm::vec4(x, 0.0f);
    m[1] = glm::vec4(y, 0.0f);
    m[2] = glm::vec4(z, 0.0f);
    const int node = addNode(cluster.m_hierarchy, -1, 1);
    cluster.m_hierarchy.localTransform[size_t(node)] = m;
    if (size_t(node) < cluster.m_hierarchy.globalTransform.size())
        cluster.m_hierarchy.globalTransform[size_t(node)] = m; // scene-root child: global == local
    ::tour::setNodeName(cluster.m_hierarchy, node, "WorldSun");
    ::tour::SceneLight sun{};
    sun.type = ::tour::SceneLight::Type::Directional;
    sun.color = be.sunColor;
    sun.intensity = be.sunIntensity;
    sun.name = "WorldSun";
    sun.flags |= ::tour::SceneLight::kSceneLightFlag_Static;
    const auto h = cluster.CreateLight(std::move(sun));
    if (!h.valid())
        return false;
    cluster.RegisterLightUri("sun/world", h);
    SetLight(cluster.m_hierarchy, uint32_t(node), h.index());
    return true;
}

// Produce a filename-safe token for embedded GI-volume paths (manifest rows
// use the first whitespace-delimited token as the path).
std::string SanitizeVfsToken(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')
            out.push_back(c);
        else
            out.push_back('_');
    }
    return out.empty() ? std::string("givolume") : out;
}

// Reads a loose bake file by its content-root-relative vfs path
// ("gi/<scene>.givolumemanifest" -> <contentDir>/gi/<scene>.givolumemanifest). Empty
// on any failure (logged by the caller — a missing bake file is "not
// baked", never fatal).
std::vector<uint8_t> ReadLooseBakeFile(const std::string& contentDir, const std::string& vfsPath) {
    std::error_code ec;
    const std::filesystem::path host = std::filesystem::path(contentDir) / vfsPath;
    if (!std::filesystem::is_regular_file(host, ec))
        return {};
    std::ifstream in(host, std::ios::binary);
    if (!in)
        return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

// Only accept files listed by the GPU baker. Rebase its flat filenames
// to gi/<stem>.* using the independent world ID or the legacy pak stem.
bool StageDdgiPages(const std::string& dir,
                    const std::string& stem,
                    std::vector<std::pair<std::string, std::vector<uint8_t>>>& blobs) {
    namespace fs = std::filesystem;
    const std::string prefix = "gi/" + stem + ".";
    std::ifstream input(fs::path(dir) / "ddgimanifest");
    std::string name, manifest;
    std::set<std::string> seen;
    uint64_t env = 0, lights = 0;
    uint32_t pageVersion = 0;
    while (std::getline(input, name)) {
        if (!name.empty() && name.back() == '\r')
            name.pop_back();
        std::error_code ec;
        constexpr std::string_view suffix = ".ddgipage";
        // Three signed int32 coordinates and two separators. Never use a
        // directory component from the manifest, even for a missing page.
        std::string_view cell(name);
        if (cell.starts_with("c1_"))
            cell.remove_prefix(3);
        if (cell.size() > 3 * 11 + 2 + suffix.size() || !cell.ends_with(suffix) ||
            cell.find_first_not_of("-0123456789_") != cell.size() - suffix.size() ||
            !seen.insert(name).second || seen.size() > smvk::ddgi::kDdgiMaxBakedPages ||
            fs::is_symlink(fs::path(dir) / name, ec) || ec) {
            tool::err() << "Invalid or duplicate DDGI page name '" << name << "'\n";
            return false;
        }
        auto bytes = ReadLooseBakeFile(dir, name);
        smvk::ddgi::BakePageHeader h;
        const uint8_t *irr, *dist, *off;
        if (!smvk::ddgi::UnpackBakePage(bytes.data(), bytes.size(), h, irr, dist, off) ||
            !tour::gi::DdgiPageLayoutMatches(h) || tour::gi::DdgiPageName(h) != name ||
            !h.sceneHash || !h.configHash || !h.envHash || !h.lightsHash ||
            (env && (pageVersion != h.version || env != h.envHash || lights != h.lightsHash))) {
            tool::err() << "Invalid or inconsistent DDGI page '" << name << "'\n";
            return false;
        }
        pageVersion = h.version;
        env = h.envHash;
        lights = h.lightsHash;
        blobs.emplace_back(prefix + name, std::move(bytes));
        manifest += prefix + name + "\n";
    }
    if (!input.eof() || input.bad() || manifest.empty()) {
        tool::err() << "Missing, empty or unreadable DDGI manifest in '" << dir << "'\n";
        return false;
    }
    tool::out() << "DDGI: " << seen.size() << " pages, "
                << (pageVersion == smvk::ddgi::BakePageHeader::kSolarVersion
                        ? unsigned(tour::gi::SolarKeyCount)
                        : 1u)
                << " lighting keys\n";
    blobs.emplace_back(prefix + "ddgimanifest",
                       std::vector<uint8_t>(manifest.begin(), manifest.end()));
    return true;
}

// Bake-file name stems (the REGULAR-volume manifest discovery only
// — the convex/probe families ride the scene's HARD giAsset
// bindings now): the pak stem first (the legacy regular-manifest
// discovery order), then the source scene stems (the artifact list
// - every listed .geometry, or the tour reference identity). Bakes
// key on the SCENE they ran over (GiBaker --scene, the .regmanifest
// stem) — without the scene stems a differently-named out pak would
// silently miss its own bakes.
std::vector<std::string> BakeStems(const Args& args) {
    std::vector<std::string> stems;
    const std::string pakStem = std::filesystem::path(args.outPak).stem().generic_string();
    if (!pakStem.empty())
        stems.push_back(pakStem);
    auto push = [&](const std::string& src) {
        if (src.empty())
            return;
        const std::string srcStem = std::filesystem::path(src).stem().generic_string();
        if (!srcStem.empty() && std::find(stems.begin(), stems.end(), srcStem) == stems.end())
            stems.push_back(srcStem);
    };
    for (const std::string& art : args.inVfsList)
        push(art);
    push(args.inVfs); // tour-reference identity (set in main)
    // The tour's OWN stem: GiBaker --regular-out names the manifest for
    // the scene id, whose default IS the tour stem. Without this row a
    // tour-stem-named regular bake silently missed its own pak whenever
    // the tour stem differed from the pak and artifact stems (the
    // sponza atrium only ever worked because sponza ~= Sponza through
    // Windows case-insensitivity; the grid's SponzaGrid/sponza_grid/
    // Sponza trio matched NOTHING and the pak published with no
    // regmanifest, no error anywhere - issue #291).
    push(args.tour);
    if (stems.empty())
        stems.push_back("pak");
    return stems;
}

bool ParseArgs(int argc, char** argv, Args& out) {
    // POSITIONAL grammar (pak.exe <vfs_path> <artifact...> [--options]):
    // the first positional = the VFS content root (was --content-dir),
    // every positional after it until the first flag = one
    // ALREADY-PROCESSED .geometry artifact (was the single --in-vfs).
    // Raw glTF NEVER cooks here - import.exe (tools/import) / the
    // editor's MeshImporter produce the artifacts; this is the clean
    // split: ONE raw-import place, ONE artifact-consumer place.
    // --tour stays a flag (the editor-authored scene overlay); with a
    // tour the artifact list may be empty (the tour's references are
    // the definition).
    std::vector<std::string> positional;
    bool sawFlag = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](std::string& dst) {
            if (i + 1 >= argc) {
                tool::err() << "Missing value for " << a << std::endl;
                return false;
            }
            dst = argv[++i];
            return true;
        };
        if (a.size() >= 2 && a[0] == '-' && a[1] == '-') {
            // The flag chain below parses this argv (the positionals
            // end at the first flag).
            sawFlag = true;
        } else if (!sawFlag) {
            positional.push_back(a);
            continue;
        } else {
            tool::err() << "Artifact '" << a
                        << "' after flags: all"
                           " artifacts come before the first --option"
                        << std::endl;
            return false;
        }
        if (a == "--out-pak") {
            if (!need(out.outPak))
                return false;
        } else if (a == "--world") {
            WorldInput world;
            if (!need(world.name) || !need(world.tour))
                return false;
            out.worlds.push_back(std::move(world));
        } else if (a == "--world-ddgi") {
            if (out.worlds.empty() || !out.worlds.back().ddgiPages.empty() ||
                !need(out.worlds.back().ddgiPages)) {
                tool::err() << "Use --world-ddgi <dir> once after its --world <name> <tour>\n";
                return false;
            }
        } else if (a == "--tour") {
            if (!need(out.tour))
                return false;
        } else if (a == "--map") {
            if (!need(out.mapFile))
                return false;
        } else if (a == "--meshopt") {
            std::string v;
            if (!need(v))
                return false;
            out.meshopt = (v == "on" || v == "1" || v == "true");
            out.explicitSet.insert("meshopt");
        } else if (a == "--overdraw") {
            std::string v;
            if (!need(v))
                return false;
            out.overdraw = std::stof(v);
        } else if (a == "--dump-manifest") {
            std::string v;
            if (!need(v))
                return false;
            out.dumpManifest = (v == "on" || v == "1" || v == "true");
        } else if (a == "--verify") {
            std::string v;
            if (!need(v))
                return false;
            out.verify = (v == "on" || v == "1" || v == "true");
        } else if (a == "--auto-ktx") {
            std::string v;
            if (!need(v))
                return false;
            out.autoKtx = (v == "on" || v == "1" || v == "true");
            out.explicitSet.insert("autoKtx");
        } else if (a == "--ignore-vfs") {
            std::string v;
            if (!need(v))
                return false;
            // CLI pin (wins over the exportSettings node's ignoreVfs):
            // skip the loose VFS bake-file discovery — everything else
            // embeds straight from the scene.
            out.ignoreVfs = (v == "on" || v == "1" || v == "true") ? 1 : 0;
        } else if (a == "--scratch-dir") {
            // Removed: the project cache joins by convention now
            // (<contentDir>/.tourmaline when it carries a cache.db),
            // never by flag. Reject explicitly rather than silently
            // ignoring a stale script flag.
            tool::err() << "--scratch-dir was removed (project cache"
                           " joins by content-root convention; the editor still"
                           " passes its store programmatically)\n";
            return false;
        } else if (a == "--compress") {
            std::string v;
            if (!need(v))
                return false;
            out.compress = (v == "on" || v == "1" || v == "true" || v == "lz4");
        } else if (a == "--lz4-accel") {
            std::string v;
            if (!need(v))
                return false;
            out.lz4Accel = std::max(1, std::stoi(v));
        } else if (a == "--sun-azimuth") {
            std::string v;
            if (!need(v))
                return false;
            out.sunAzimuth = std::stof(v);
            out.explicitSet.insert("sunAzimuth");
        } else if (a == "--sun-elevation") {
            std::string v;
            if (!need(v))
                return false;
            out.sunElevation = std::stof(v);
            out.explicitSet.insert("sunElevation");
        } else if (a == "--sun-intensity") {
            std::string v;
            if (!need(v))
                return false;
            out.sunIntensity = std::stof(v);
            out.explicitSet.insert("sunIntensity");
        } else if (a == "--sky-intensity") {
            std::string v;
            if (!need(v))
                return false;
            out.skyIntensity = std::stof(v);
            out.explicitSet.insert("skyIntensity");
        } else if (a == "--sun-color") {
            std::string v;
            if (!need(v))
                return false;
            for (char& c : v)
                if (c == ',')
                    c = ' ';
            std::istringstream in(v);
            glm::vec3 c = out.sunColor;
            if (in >> c.x >> c.y >> c.z)
                out.sunColor = c;
            else {
                tool::err() << "Bad --sun-color (want r,g,b): " << v << std::endl;
                return false;
            }
            out.explicitSet.insert("sunColor");
        } else if (a == "--ddgi-pages") {
            if (!need(out.ddgiPages))
                return false;
        } else if (a == "--gi-probe") {
            std::string v;
            if (!need(v))
                return false;
            out.giProbes.push_back(v);
        } else if (a == "--content-set") {
            std::string v;
            if (!need(v))
                return false;
            out.contentSet.push_back(v);
        } else if (a == "--exclude-vfs") {
            std::string v;
            if (!need(v))
                return false;
            out.excludeVfsPaths.push_back(v);
        } else if (a == "--sound-id") {
            // --sound-id <vfs path> <0xhex id> (repeatable): the
            // recipe build's id table slice for the sounds this
            // scene references.
            std::string v;
            if (!need(v))
                return false;
            std::string idTok;
            if (!need(idTok))
                return false;
            uint64_t id = 0;
            try {
                id = std::stoull(idTok, nullptr, 0);
            } catch (...) {
                tool::err() << "bad --sound-id value: " << idTok << std::endl;
                return false;
            }
            out.soundIds.emplace_back(v, id);
        } else if (a == "--schema") {
            // --schema <.nodeschema file> (repeatable): the
            // project's node schemas (Engine/Scene/node_schema.h)
            // — cooked into the pak's "#schemas" registry blob the
            // runtime + the generated project::types decode the
            // scene's v19 schema-association rows against.
            std::string v;
            if (!need(v))
                return false;
            out.schemaFiles.push_back(std::move(v));
        } else if (a == "--dump-pak") {
            if (!need(out.dumpPak))
                return false;
        } else if (a == "--dump-node") {
            std::string v;
            if (!need(v))
                return false;
            out.dumpNodes.push_back(static_cast<uint32_t>(std::stoul(v)));
        } else if (a == "--terrain") {
            if (!need(out.terrainDir))
                return false;
        } else if (a == "--shaders") {
            if (!need(out.shaderDir))
                return false;
        } else if (a == "--shaders-list") {
            if (!need(out.shaderList))
                return false;
        } else if (a == "--level") {
            if (!need(out.levelName))
                return false;
        } else if (a == "--help" || a == "-h") {
            return false;
        } else {
            tool::err() << "Unknown arg: " << a << std::endl;
            return false;
        }
    }
    // Positionals: [0] = the VFS root, [1..] = the artifact list.
    if (!out.dumpPak.empty())
        return true; // inspection mode needs no cook inputs
    // The SHADER PACK mode needs no VFS root either (the --shaders dir
    // / --shaders-list file are host paths, not VFS trees).
    if ((!out.shaderDir.empty() || !out.shaderList.empty()) && positional.empty())
        return true;
    if (positional.empty() && out.mapFile.empty()) {
        tool::err() << "Required: pak.exe <vfs_path> <artifact...> [--options]"
                       " - the VFS content root + the processed .geometry list"
                       " (import raw glTF with import.exe / the editor first)"
                    << std::endl;
        return false;
    }
    if (!positional.empty())
        out.contentDir = positional[0];
    if (positional.size() > 1) {
        out.inVfsList.assign(positional.begin() + 1, positional.end());
        out.inVfs = out.inVfsList.front();
    }
    if (out.inVfsList.empty() && out.tour.empty() && out.worlds.empty() && out.terrainDir.empty() &&
        out.contentSet.empty() && out.shaderDir.empty() && out.shaderList.empty() &&
        out.mapFile.empty()) {
        tool::err() << "Required: at least one artifact .geometry (or --tour"
                       " <scene.tour> - the editor-authored definition), and"
                       " --out-pak <host path> (--terrain <dir> alone cooks a"
                       " terrain-only pak; --content-set <vfs>... alone cooks an"
                       " asset-only pak)"
                    << std::endl;
        return false;
    }
    if (out.outPak.empty()) {
        tool::err() << "Required: --out-pak <host path>" << std::endl;
        return false;
    }
    // --tour is the DEFINITION (self-contained: the source glTF rides
    // as root reference #0) — no artifact inference needed.
    return true;
}

void Usage() {
    tool::out() << "pak.exe <vfs_path> <artifact...> [--options]\n"
                << "          pak.exe F:/content models/sponza/Sponza.geometry\n"
                << "              --out-pak F:/content/paks/sponza.pak [...]\n"
                << "          (ASSEMBLY ONLY: cooked artifacts + loose bake\n"
                << "          files in, .pak out. import.exe derives the\n"
                << "          artifacts, cook.exe runs the bakes (GI/cubemaps/\n"
                << "          LODs/meshlets) + writes them back with <stem>.cooked.\n"
                << "          Pak refuses uncooked/stale artifacts. No bakes run\n"
                << "          here, so there are no bake flags.)\n"
                << "          [--tour <scene.tour>] [--out-pak <host path>]\n"
                << "          [--verify on|off] [--dump-pak <pak path>]\n"
                << "          [--dump-manifest on|off] [--dump-node <id> ...]\n"
                << "          [--meshopt on|off] [--overdraw 1.05]\n"
                << "          [--ignore-vfs on|off] (skip the loose gi/ bake-file\n"
                << "           discovery - the scene's own content only; the\n"
                << "           tour's exportSettings node defaults it)\n"
                << "          [--auto-ktx on|off]\n"
                << "          [--sun-azimuth 30 --sun-elevation 55\n"
                << "           --sun-intensity 10000 --sky-intensity 6000\n"
                << "           --sun-color 1,0.95,0.9]\n"
                << "          [--gi-probe <name> ...] [--compress on|off]\n"
                << "          [--ddgi-pages <GPU bake directory>]\n"
                << "          [--world <name> <tour> [--world-ddgi <dir>]]...\n"
                << "          [--lz4-accel 1]\n"
                << "          [--terrain <terrain_src dir>]\n"
                << "          [--shaders <compiled .spv dir>] (SHADER PACK:"
                << "           the recursive *.spv tree embeds verbatim as"
                << "           Shader blobs under content/shaders/ — the"
                << "           engine-shaders.pak mode; every blob's SPIR-V"
                << "           magic is validated)\n";
}

// Little-endian cursor over a MeshBlob payload for manifest printing. Mesh
// blob layout is defined by cluster_serializer.cpp (see the MeshBlob block):
//   str uri | u32 vertCount | u32 indexCount | u32 surfCount | surfaces |
//   vec3 aabbMin | vec3 aabbMax | f32 sphere | u32 topology |
//   LodInfo{groupId,lodIndex,candidateCount,f32 simplifyError,
//           f32 screenThreshold,triCount,f32 acmr} | vertex/index payloads
struct DumpCursor {
    std::span<const uint8_t> img;
    size_t off = 0;
    bool ok = true;
    uint32_t u32() {
        uint32_t v = 0;
        if (off + 4 > img.size())
            ok = false;
        else {
            memcpy(&v, img.data() + off, 4);
            off += 4;
        }
        return v;
    }
    int32_t i32() {
        return static_cast<int32_t>(u32());
    }
    uint64_t u64() {
        uint64_t v = 0;
        if (off + 8 > img.size())
            ok = false;
        else {
            memcpy(&v, img.data() + off, 8);
            off += 8;
        }
        return v;
    }
    float f32() {
        float v = 0.0f;
        if (off + 4 > img.size())
            ok = false;
        else {
            memcpy(&v, img.data() + off, 4);
            off += 4;
        }
        return v;
    }
    std::string str() {
        const uint32_t n = u32();
        if (!ok || off + n > img.size()) {
            ok = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(img.data() + off), n);
        off += n;
        return s;
    }
};

// Prints meshes/materials/textures read back from the written pak (never
// from the in-memory ::tour::WorldPage, so the dump reflects the actual bytes).
void DumpManifestFromPak(const tour::PakReader& reader,
                         const std::vector<uint32_t>& onlyNodes = {}) {
    tool::out() << "  manifest (pak-sourced):\n";

    // Meshes.
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Mesh)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t vc = c.u32();
        const uint32_t ic = c.u32();
        const uint32_t sc = c.u32();
        // Same sanity bounds as the runtime reader (DeserializeCluster):
        // a stale (pre-lightmap-transform) or corrupt blob misaligns
        // every field below into vertex payload bytes. Without this the
        // uv-sweep audit walks garbage indices OOB and AVs instead of
        // reporting the blob.
        if (!c.ok || vc == 0 || vc > 16 * 1024 * 1024 || ic > 64 * 1024 * 1024 || sc > 4096) {
            tool::out() << "    [truncated mesh blob: " << e->path << "]\n";
            continue;
        }
        for (uint32_t s = 0; s < sc; ++s) {
            (void)c.u32();
            (void)c.u32();
            (void)c.i32();
        }
        for (int k = 0; k < 6; ++k)
            (void)c.f32(); // aabb min/max
        (void)c.f32();     // sphere
        (void)c.u32();     // topology
        const uint32_t groupId = c.u32();
        const uint32_t lodIndex = c.u32();
        const uint32_t candidates = c.u32();
        const float simplifyError = c.f32();
        (void)c.f32(); // screenThreshold
        const uint32_t tris = c.u32();
        const float acmr = c.f32();
        const uint32_t lmChunk = c.u32();
        const uint32_t lmXforms = c.u32();
        std::vector<float> lmXf;
        if (c.ok && lmXforms <= 1024 * 1024 && c.off + (size_t)lmXforms * 16 <= c.img.size()) {
            lmXf.resize((size_t)lmXforms * 4);
            memcpy(lmXf.data(), c.img.data() + c.off, (size_t)lmXforms * 16);
            c.off += (size_t)lmXforms * 16;
        } else {
            // Stale (pre-lightmap-transform) or corrupt blob: the count
            // field is vertex payload, not a count. Mark truncated so the
            // audit below is skipped instead of reading OOB (AV).
            c.ok = false;
        }
        if (!c.ok) {
            tool::out() << "    [truncated mesh blob: " << e->path << "]\n";
            continue;
        }
        // ---- stream layout (packed-SoA; see cluster_serializer.cpp) ----
        // Mesh blobs (marker 2): [u32 layout marker | u64 posOff |
        // u64 shadeOff | u64 lmOff | u64 idxOff |
        // ::tour::PackedVertexPosition[] | ::tour::PackedVertexShading[16B] |
        // ::tour::PackedVertexLightmap[8B, optional] | u32[]]. Chart data rides
        // the SEPARATE lightmap stream (lmOff = 0 = none); positions
        // are float3 at pos, stride 12.
        size_t posBase = 0, lmBase = 0, idxBase = 0;
        {
            const uint32_t layout = c.u32();
            const uint64_t posOff = c.u64();
            const uint64_t shadeOff = c.u64();
            const uint64_t lmOff = c.u64();
            const uint64_t idxOff = c.u64();
            if (!c.ok || layout != 2u ||
                (size_t)posOff + (size_t)vc * sizeof(tour::PackedVertexPosition) > c.img.size() ||
                (size_t)shadeOff + (size_t)vc * sizeof(tour::PackedVertexShading) > c.img.size() ||
                lmOff + size_t(lmOff != 0) * vc * sizeof(tour::PackedVertexLightmap) >
                    c.img.size() ||
                (size_t)idxOff + (size_t)ic * 4 > c.img.size()) {
                tool::out() << "    [truncated mesh blob: " << e->path << "]\n";
                continue;
            }
            posBase = (size_t)posOff;
            lmBase = (size_t)lmOff;
            idxBase = (size_t)idxOff;
        }
        // chart-local uv + chart id probe (the optional lightmap
        // stream; lmBase 0 = the blob carries no chart data).
        auto chartAt = [&](size_t v) -> std::tuple<float, float, uint32_t> {
            if (lmBase == 0)
                return {0.0f, 0.0f, 0xFFFFFFFFu};
            const uint8_t* p = c.img.data() + lmBase + v * sizeof(tour::PackedVertexLightmap);
            uint32_t cuv = 0, cid = 0;
            memcpy(&cuv, p + 0, 4);
            memcpy(&cid, p + 4, 4);
            return {float(cuv & 0xFFFFu) / 65535.0f, float(cuv >> 16) / 65535.0f, cid};
        };
        // Vertex-attribute probe shared by the classic-index walk and
        // the meshlet walk below: EVERY attribute must come from the
        // SAME final vertex (the meshlet audit's whole point).
        auto atlasAt = [&](size_t v) -> std::pair<float, float> {
            const auto [cu, cv, cid] = chartAt(v);
            if (cid != 0xFFFFFFFFu && (size_t)cid < lmXf.size() / 4) {
                const float* xf = lmXf.data() + (size_t)cid * 4;
                return {cu * xf[0] + xf[2], cv * xf[1] + xf[3]};
            }
            return {cu, cv};
        };
        // ---- atlas-uv sweep audit (lightmap seam detector) ----
        // Atlas uvs resolve on the fly as chartUv * xform.scale +
        // xform.offset (same math as the VS unpack). A triangle spanning
        // distant atlas regions flags a stamping bug; within one chart
        // rect a triangle spans at most 256/atlasW + 256/atlasH (charts
        // are capped at 256x256 texels; tall/short atlases make that
        // aspect-dependent, e.g. 2047x871 -> 0.42), so 0.45 flags only
        // genuine cross-rect sweeps.
        float maxUv2Span = 0.0f;
        uint32_t bigUv2Tris = 0;
        // Canonical (sorted) triangle key for set comparison.
        auto triKey = [](uint32_t a, uint32_t b, uint32_t d) {
            uint32_t mn = std::min({a, b, d});
            uint32_t mx = std::max({a, b, d});
            uint32_t mid = a + b + d - mn - mx;
            return uint64_t(mn) * 4294967296ull + uint64_t(mid) * 65536ull + mx;
        };
        std::unordered_set<uint64_t> classicTris;
        // ---- chart-id slice audit (stale-id detector) ----
        // The runtime resolves xforms[chartOffset + chartId] with NO
        // bounds check (gfxfilter.hlsli): a vertex whose chartId is
        // neither 0xFFFFFFFF nor inside its own mesh's xform slice
        // samples another mesh's transform (or OOB garbage) — isolated
        // triangles in wrong rects + black regions, positions perfect.
        // The atlasAt probe above bounds-checks and silently falls
        // back, so this fault is invisible to the sweep/density
        // audits: count it explicitly. chartidmax = max non-FFFFFFFF
        // chartId over ALL vertices; oobslice = triangle corners with
        // a stamped-looking id past the mesh's own xform count.
        uint32_t chartIdMax = 0;
        bool haveChartId = false;
        uint32_t oobSlice = 0;
        for (uint32_t v = 0; v < vc; ++v) {
            const auto [cu0, cv0, cid] = chartAt(v);
            (void)cu0;
            (void)cv0;
            if (cid != 0xFFFFFFFFu) {
                haveChartId = true;
                chartIdMax = std::max(chartIdMax, cid);
            }
        }
        if (lmChunk != 0xFFFFFFFFu && idxBase + (size_t)ic * 4 <= c.img.size()) {
            for (uint32_t t = 0; t * 3 + 3 <= ic; ++t) {
                uint32_t ix[3] = {};
                memcpy(ix, c.img.data() + idxBase + (size_t)t * 12, 12);
                for (int k = 0; k < 3; ++k) {
                    if (ix[k] >= vc)
                        continue;
                    const auto [cu1, cv1, cid] = chartAt(ix[k]);
                    (void)cu1;
                    (void)cv1;
                    if (cid != 0xFFFFFFFFu && (size_t)cid >= lmXf.size() / 4)
                        ++oobSlice;
                }
            }
        }
        // ---- texel-distance uniformity audit ----
        // Per triangle: atlas-uv area / world area (geometric-mean
        // scale, dimensionless per meter^2). Uniform charting gives one
        // scale for every triangle of the scene; sparse charts whose
        // footprint-shrink compresses distant geometry into a few
        // texels, and clamped seam corners, show up as outliers. Each
        // outlier triangle is attributed to its chart + whether any
        // corner sits on the chart-local [0,1] clamp boundary (the
        // shrink-rebuild clamp) so the mechanism reads directly:
        // clamped outliers = footprint compression, non-clamped = a
        // genuinely different-density chart (sliver inner region).
        struct DensTri {
            uint32_t chart;
            float scale;
            bool clamped;
        };
        std::vector<DensTri> densTris;
        uint32_t densDegenerateUv = 0, densClampVerts = 0;
        std::unordered_map<uint32_t, uint32_t> chartOut, chartDeg;
        if (lmChunk != 0xFFFFFFFFu && idxBase + (size_t)ic * 4 <= c.img.size()) {
            auto posAt = [&](size_t v) {
                float p[3];
                memcpy(p, c.img.data() + posBase + v * sizeof(tour::PackedVertexPosition), 12);
                return glm::vec3(p[0], p[1], p[2]);
            };
            for (uint32_t t = 0; t * 3 + 3 <= ic; ++t) {
                uint32_t ix[3] = {};
                memcpy(ix, c.img.data() + idxBase + (size_t)t * 12, 12);
                const glm::vec3 p0 = posAt(ix[0]);
                const glm::vec3 p1 = posAt(ix[1]);
                const glm::vec3 p2 = posAt(ix[2]);
                const float worldA = 0.5f * glm::length(glm::cross(p1 - p0, p2 - p0));
                uint32_t chart = 0xFFFFFFFFu;
                bool clamped = false;
                for (int k = 0; k < 3; ++k) {
                    const auto [cu, cv, cid] = chartAt(ix[k]);
                    if (cid != 0xFFFFFFFFu && chart == 0xFFFFFFFFu)
                        chart = cid;
                    if (cu <= 1e-4f || cu >= 1.0f - 1e-4f || cv <= 1e-4f || cv >= 1.0f - 1e-4f) {
                        clamped = true;
                        ++densClampVerts;
                    }
                }
                const auto a0 = atlasAt(ix[0]);
                const auto a1 = atlasAt(ix[1]);
                const auto a2 = atlasAt(ix[2]);
                const float uvA = 0.5f * std::abs((a1.first - a0.first) * (a2.second - a0.second) -
                                                  (a2.first - a0.first) * (a1.second - a0.second));
                if (worldA < 1e-12f)
                    continue;
                if (uvA <= 0.0f) {
                    ++densDegenerateUv; // fully-clamped triangle:
                    // zero atlas area on real
                    // geometry
                    if (chart != 0xFFFFFFFFu)
                        ++chartDeg[chart];
                    continue;
                }
                densTris.push_back({chart, std::sqrt(uvA / worldA), clamped});
            }
        }
        float densMed = 0.0f, densP90 = 0.0f, densMax = 0.0f;
        uint32_t densOut = 0, densOutClamped = 0;
        uint32_t worstChart = 0xFFFFFFFFu, worstChartOut = 0;
        if (!densTris.empty()) {
            std::vector<float> densScales;
            densScales.reserve(densTris.size());
            for (const DensTri& d : densTris)
                densScales.push_back(d.scale);
            std::sort(densScales.begin(), densScales.end());
            densMed = densScales[densScales.size() / 2];
            densP90 = densScales[(densScales.size() * 9) / 10];
            densMax = densScales.back();
            std::unordered_map<uint32_t, uint32_t> chartOutAll;
            for (const DensTri& d : densTris) {
                if (d.scale > densMed * 8.0f || d.scale < densMed / 8.0f) {
                    ++densOut;
                    if (d.clamped)
                        ++densOutClamped;
                    if (d.chart != 0xFFFFFFFFu && ++chartOutAll[d.chart] > worstChartOut) {
                        worstChartOut = chartOutAll[d.chart];
                        worstChart = d.chart;
                    }
                }
            }
        }
        if (lmChunk != 0xFFFFFFFFu && idxBase + (size_t)ic * 4 <= c.img.size()) {
            for (uint32_t t = 0; t * 3 + 3 <= ic; ++t) {
                uint32_t ix[3] = {};
                memcpy(ix, c.img.data() + idxBase + (size_t)t * 12, 12);
                const auto a = atlasAt(ix[0]);
                const auto b = atlasAt(ix[1]);
                const auto d = atlasAt(ix[2]);
                const float duv0 = std::abs(a.first - b.first) + std::abs(a.second - b.second);
                const float duv1 = std::abs(a.first - d.first) + std::abs(a.second - d.second);
                const float duv2 = std::abs(b.first - d.first) + std::abs(b.second - d.second);
                const float span = std::max({duv0, duv1, duv2});
                if (span > maxUv2Span)
                    maxUv2Span = span;
                if (span > 0.45f)
                    ++bigUv2Tris;
                classicTris.insert(triKey(ix[0], ix[1], ix[2]));
            }
        }
        // Payload skip to the meshlet trailer (recorded stream offsets).
        c.off = idxBase + (size_t)ic * 4;
        uint32_t meshlets = 0;
        if (c.off < c.img.size()) {
            if (c.off + 4 <= c.img.size())
                meshlets = c.u32();
            else
                c.ok = false;
        }
        if (!c.ok) {
            tool::out() << "    [truncated mesh blob: " << e->path << "]\n";
            continue;
        }
        // ---- meshlet-walk audit: localIndex -> window -> global ----
        // Reproduces the runtime indirection exactly (gpu_scene_static.cpp's
        // AppendMeshlet + meshlet.h's BuildMeshletIndirectCommands):
        //   local   = triangles[triangleOffset + k]
        //   global  = vertices[vertexOffset + local]
        // then EVERY attribute (uv1/chartId here) must come from that
        // same global vertex. Verifies the serialized trailer against
        // the vertex payload it ships with:
        //   mlbadlocal: meshlet-local id >= vertexCount (corrupt tri)
        //   mloob:      window id >= vertex count (STALE windows
        //               referencing a pre-seam-dup vertex layout — the
        //               "meshlets built before lightmap split" bug)
        //   mlbigtris:  atlas-uv2 sweep over the meshlet topology
        //               (>0.45 = a meshlet triangle sampling a distant
        //               atlas region)
        //   mlsetdiff:  symmetric triangle-set difference vs the
        //               classic index buffer (healthy: only degenerate
        //               classic tris dropped by the builder)
        uint32_t mlBadLocal = 0, mlOob = 0, mlBigTris = 0, mlSetDiff = 0;
        bool mlTruncated = false;
        if (meshlets > 0) {
            // Trailer layout mirrors the serializer: meshlet records
            // (4 u32 + bound vec3+f + cone vec3+vec3+f = 60 B), then
            // the u32 window, then the u8 triangle bytes.
            struct MlRec {
                uint32_t vertexOffset, vertexCount, triangleOffset, triangleCount;
            };
            std::vector<MlRec> recs(meshlets);
            for (uint32_t m = 0; m < meshlets && c.ok; ++m) {
                recs[m].vertexOffset = c.u32();
                recs[m].vertexCount = c.u32();
                recs[m].triangleOffset = c.u32();
                recs[m].triangleCount = c.u32();
                for (int f = 0; f < 3; ++f)
                    (void)c.f32(); // center
                (void)c.f32();     // radius
                for (int f = 0; f < 3; ++f)
                    (void)c.f32(); // apex
                for (int f = 0; f < 3; ++f)
                    (void)c.f32(); // axis
                (void)c.f32();     // cutoff
            }
            std::vector<uint32_t> window;
            std::vector<uint8_t> mlTris;
            if (c.ok) {
                const uint32_t wc = c.u32();
                if (c.ok && wc <= 64 * 1024 * 1024 && c.off + (size_t)wc * 4 <= c.img.size()) {
                    window.resize(wc);
                    if (wc)
                        memcpy(window.data(), c.img.data() + c.off, (size_t)wc * 4);
                    c.off += (size_t)wc * 4;
                } else {
                    c.ok = false;
                }
            }
            if (c.ok) {
                const uint32_t tc = c.u32();
                if (c.ok && tc <= 64 * 1024 * 1024 && c.off + tc <= c.img.size()) {
                    mlTris.resize(tc);
                    if (tc)
                        memcpy(mlTris.data(), c.img.data() + c.off, tc);
                    c.off += tc;
                } else {
                    c.ok = false;
                }
            }
            if (!c.ok) {
                mlTruncated = true;
            } else {
                std::unordered_set<uint64_t> mlTriSet;
                for (const MlRec& m : recs) {
                    for (uint32_t t = 0; t < m.triangleCount; ++t) {
                        const size_t base = (size_t)m.triangleOffset + (size_t)t * 3;
                        if (base + 3 > mlTris.size()) {
                            ++mlBadLocal;
                            continue;
                        }
                        uint32_t g[3];
                        bool bad = false;
                        for (int k = 0; k < 3; ++k) {
                            const uint32_t local = mlTris[base + k];
                            if (local >= m.vertexCount) {
                                bad = true;
                                break;
                            }
                            const size_t w = (size_t)m.vertexOffset + local;
                            if (w >= window.size()) {
                                bad = true;
                                break;
                            }
                            g[k] = window[w];
                            if (g[k] >= vc) {
                                bad = true;
                                ++mlOob; // window id past the vertex
                                // payload: stale windows
                                break;
                            }
                        }
                        if (bad) {
                            ++mlBadLocal;
                            continue;
                        }
                        mlTriSet.insert(triKey(g[0], g[1], g[2]));
                        if (lmChunk != 0xFFFFFFFFu) {
                            const auto a = atlasAt(g[0]);
                            const auto b = atlasAt(g[1]);
                            const auto d = atlasAt(g[2]);
                            const float duv0 =
                                std::abs(a.first - b.first) + std::abs(a.second - b.second);
                            const float duv1 =
                                std::abs(a.first - d.first) + std::abs(a.second - d.second);
                            const float duv2 =
                                std::abs(b.first - d.first) + std::abs(b.second - d.second);
                            if (std::max({duv0, duv1, duv2}) > 0.45f)
                                ++mlBigTris;
                        }
                    }
                }
                // Symmetric set difference: classic-tris missing from
                // the meshlet walk + meshlet tris absent classically.
                if (lmChunk != 0xFFFFFFFFu) {
                    for (uint64_t key : classicTris)
                        if (mlTriSet.count(key) == 0)
                            ++mlSetDiff;
                    for (uint64_t key : mlTriSet)
                        if (classicTris.count(key) == 0)
                            ++mlSetDiff;
                }
            }
        }
        if (mlTruncated) {
            tool::out() << "    [truncated meshlet trailer: " << e->path << "]\n";
            continue;
        }
        tool::out() << "    mesh " << uri << " verts=" << vc << " idx=" << ic
                    << " lod{g=" << groupId << " i=" << lodIndex << " n=" << candidates
                    << " tris=" << tris << " err=" << simplifyError << " acmr=" << acmr << "}"
                    << " meshlets=" << meshlets
                    << " lmChunk=" << (lmChunk == 0xFFFFFFFFu ? -1 : int(lmChunk));
        if (lmChunk != 0xFFFFFFFFu)
            tool::out() << " charts=" << lmXforms << " uv2span=" << maxUv2Span
                        << " bigtris=" << bigUv2Tris << " densmed=" << densMed
                        << " densp90=" << densP90 << " densmax=" << densMax
                        << " densout=" << densOut << " outclamp=" << densOutClamped
                        << " degenuv=" << densDegenerateUv
                        << " worstchart=" << (worstChart == 0xFFFFFFFFu ? -1 : int(worstChart))
                        << "/" << worstChartOut
                        << " chartidmax=" << (haveChartId ? int(chartIdMax) : -1)
                        << " oobslice=" << oobSlice;
        if (meshlets > 0)
            tool::out() << " mlbigtris=" << mlBigTris << " mlsetdiff=" << mlSetDiff
                        << " mlbadlocal=" << mlBadLocal << " mloob=" << mlOob;
        tool::out() << "\n";
    }

    // Materials (blob: str uri | 128B ::tour::MaterialValues | u32 shading |
    // u32 alpha | f32 cutoff | u32 doubleSided | 5x str texUris
    // (baseColor, metallicRoughness, normal, occlusion, emissive) |
    // u32 castsShadows).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Material)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        if (c.off + 128 > c.img.size()) {
            tool::out() << "    mat  " << uri << " [truncated values]\n";
            continue;
        }
        // Decode the texture-slot indices baked into ::tour::MaterialValues
        // (textures ivec4 at byte 32, textures2 ivec4 at byte 48;
        // see Engine/Renderer/mesh.h) alongside the URI strings the
        // runtime remaps them through. Metallic/roughness ride params
        // (byte 64: x=cutoff, y=metallic, z=roughness).
        int32_t slots[5] = {-9, -9, -9, -9, -9};
        for (int k = 0; k < 4; ++k) {
            int32_t v = 0;
            memcpy(&v, c.img.data() + c.off + 32 + k * 4, 4);
            slots[k] = v;
        }
        {
            int32_t v = 0;
            memcpy(&v, c.img.data() + c.off + 48, 4);
            slots[4] = v;
        }
        float metal = 0.0f, rough = 0.0f;
        memcpy(&metal, c.img.data() + c.off + 68, 4);
        memcpy(&rough, c.img.data() + c.off + 72, 4);
        c.off += 128;
        const uint32_t shading = c.u32();
        const uint32_t alpha = c.u32();
        const float cutoff = c.f32();
        const uint32_t ds = c.u32();
        std::string texUris[5];
        for (int k = 0; k < 5; ++k)
            texUris[k] = c.str();
        const uint32_t cs = c.u32();
        if (!c.ok) {
            tool::out() << "    mat  " << uri << " [truncated blob]\n";
            continue;
        }
        tool::out() << "    mat  " << uri << " shading=" << shading << " alpha=" << alpha
                    << " cutoff=" << cutoff << " ds=" << ds << " cast=" << cs << " metal=" << metal
                    << " rough=" << rough << "\n";
        static const char* kNames[5] = {"bc", "mr", "n", "occ", "e"};
        for (int k = 0; k < 5; ++k) {
            tool::out() << "      " << kNames[k] << " slot=" << slots[k]
                        << " uri=" << (texUris[k].empty() ? "<none>" : texUris[k]) << "\n";
        }
    }

    // GI registry (named bake files: kind + stem).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Gi)) {
        std::vector<tour::GiBinding> bindings;
        std::string gerr;
        if (!smvk::ParseGiRegistryBlob(reader.Payload(*e), bindings, gerr)) {
            tool::out() << "    [malformed gi registry blob: " << e->path << "]\n";
            continue;
        }
        for (const auto& b : bindings) {
            tool::out() << "    gi   "
                        << (b.kind == tour::GiBinding::Kind::Lightmap ? "lightmap" : "probe")
                        << " '" << b.name << "'\n";
        }
    }

    // Textures (embedded .ktx2 byte sizes; v4 digested payloads parse
    // through the v4 reader first — the legacy v3 parse alone reads
    // every digested blob as malformed).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Texture)) {
        tour::PakTexturePayload p;
        if (tour::ParseTexturePayloadV4(reader.Payload(*e), p) ||
            tour::ParseTexturePayload(reader.Payload(*e), p)) {
            tool::out() << "    tex  " << p.uri << " (" << p.ktxBytes.size() << " B"
                        << (p.digest.empty() ? "" : " digested") << ")\n";
        } else {
            tool::out() << "    [malformed texture blob: " << e->path << "]\n";
        }
    }

    // Lights (blob: str uri | u32 type | vec3 color | f32 intensity |
    // f32 range | f32 inner | f32 outer | str name).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Light)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t type = c.u32();
        const float r = c.f32(), g = c.f32(), b = c.f32();
        const float intensity = c.f32(), range = c.f32();
        const float inner = c.f32(), outer = c.f32();
        const std::string name = c.str();
        if (!c.ok) {
            tool::out() << "    [truncated light blob: " << e->path << "]\n";
            continue;
        }
        const char* tname = type == 0 ? "dir" : (type == 2 ? "spot" : "point");
        tool::out() << "    light " << uri << " '" << name << "' " << tname << " rgb=(" << r << ","
                    << g << "," << b << ")"
                    << " I=" << intensity << " range=" << range;
        if (type == 2)
            tool::out() << " inner=" << inner << " outer=" << outer;
        tool::out() << "\n";
    }

    // Cameras (blob: str uri | u32 projection | f32 fovY | f32 orthoHalfH
    // | f32 near | f32 far | str name).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Camera)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t proj = c.u32();
        const float fovY = c.f32(), halfH = c.f32();
        const float nearClip = c.f32(), farClip = c.f32();
        const std::string name = c.str();
        if (!c.ok || proj > 1) {
            tool::out() << "    [truncated camera blob: " << e->path << "]\n";
            continue;
        }
        tool::out() << "    camera " << uri << " '" << name << "' "
                    << (proj == 1 ? "ortho" : "persp") << " fovY=" << fovY << " halfH=" << halfH
                    << " near=" << nearClip << " far=" << farClip << "\n";
    }

    // Scene graph (names + parent links + mesh/material/light/camera pak
    // ids + noLM). Layout mirrors cluster_serializer.cpp: u32 nodes |
    // hierarchy (5xi32) | localTransforms (16xf32) | meshPairs | matPairs
    // | namePairs | nodeNames | matNames | static section | noLM (v3) |
    // light pairs (v4) | name (v5) | dither (v6) | visibility (v7) |
    // camera pairs (v8; definitions are Camera blobs).
    // Scene blobs iterate in TOC order; the index + name come from the
    // discovery table so multi-scene paks read per scene.
    std::unordered_map<std::string, std::pair<size_t, std::string>> sceneInfo;
    {
        std::string lerr;
        auto infos = smvk::ListPakScenes(reader, &lerr);
        for (size_t i = 0; i < infos.size(); ++i)
            sceneInfo[infos[i].tocPath] = {i, infos[i].name};
    }
    size_t sceneIdx = 0;
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Scene)) {
        DumpCursor c{reader.Payload(*e), 0};
        const uint32_t nodeCount = c.u32();
        if (!c.ok || nodeCount == 0 || nodeCount > 1024 * 1024) {
            tool::out() << "    [bad scene blob]\n";
            continue;
        }
        const auto infoIt = sceneInfo.find(e->path);
        const size_t dispIdx = infoIt != sceneInfo.end() ? infoIt->second.first : sceneIdx;
        const std::string dispName =
            infoIt != sceneInfo.end() ? infoIt->second.second : std::string{};
        ++sceneIdx;
        tool::out() << "    scene[" << dispIdx << "] '" << dispName << "' (" << e->path << "):\n";
        std::vector<int32_t> parent(nodeCount, -1);
        for (uint32_t i = 0; i < nodeCount; ++i) {
            parent[i] = c.i32();
            (void)c.i32();
            (void)c.i32();
            (void)c.i32();
            (void)c.i32();
        }
        // Local transforms (pinpoint checks print them; the full mat4
        // kept so the pinpoint can dump rotation/scale columns too).
        std::vector<float> localT(nodeCount * 3, 0.0f);
        std::vector<float> localM(nodeCount * 16, 0.0f);
        for (uint32_t i = 0; i < nodeCount; ++i) {
            float m[16];
            for (int k = 0; k < 16; ++k)
                m[k] = c.f32();
            localT[i * 3 + 0] = m[12];
            localT[i * 3 + 1] = m[13];
            localT[i * 3 + 2] = m[14];
            for (int k = 0; k < 16; ++k)
                localM[i * 16 + k] = m[k];
        }
        std::unordered_map<uint32_t, uint32_t> meshMap, matMap, nameMap;
        const uint32_t meshPairs = c.u32();
        for (uint32_t i = 0; i < meshPairs; ++i) {
            const uint32_t n = c.u32(), id = c.u32();
            meshMap[n] = id;
        }
        const uint32_t matPairs = c.u32();
        for (uint32_t i = 0; i < matPairs; ++i) {
            const uint32_t n = c.u32(), id = c.u32();
            matMap[n] = id;
        }
        const uint32_t namePairs = c.u32();
        for (uint32_t i = 0; i < namePairs; ++i) {
            const uint32_t n = c.u32(), id = c.u32();
            nameMap[n] = id;
        }
        const uint32_t nameCount = c.u32();
        std::vector<std::string> names;
        for (uint32_t i = 0; i < nameCount; ++i)
            names.push_back(c.str());
        const uint32_t matNameCount = c.u32();
        for (uint32_t i = 0; i < matNameCount; ++i)
            (void)c.str();
        std::vector<uint8_t> noLm, dither;
        std::unordered_map<uint32_t, uint32_t> lightMap; // node -> light pak id
        std::unordered_map<uint32_t, uint32_t> camMap;   // node -> camera pak id
        if (c.off < c.img.size()) {
            const uint32_t sc = c.u32();
            if (c.ok && sc == nodeCount) {
                // static section bytes (skip) ...
                if (c.off + sc > c.img.size())
                    c.ok = false;
                else
                    c.off += sc;
                // ... then the v3 noLM section.
                if (c.ok && c.off < c.img.size()) {
                    const uint32_t lc = c.u32();
                    if (c.ok && lc == nodeCount && c.off + lc <= c.img.size()) {
                        noLm.assign(c.img.data() + c.off, c.img.data() + c.off + lc);
                        c.off += lc;
                    }
                }
                // ... then the v4 light pairs (node, lightPakId); the
                // definitions are the Light blobs printed above.
                if (c.ok && c.off < c.img.size()) {
                    const uint32_t lightPairs = c.u32();
                    if (!c.ok || lightPairs > 1024 * 1024)
                        c.ok = false;
                    else {
                        for (uint32_t li = 0; li < lightPairs && c.ok; ++li) {
                            const uint32_t n = c.u32(), id = c.u32();
                            lightMap[n] = id;
                        }
                    }
                }
                // ... then the v5 name (skip) and the v6 dither section.
                if (c.ok && c.off < c.img.size()) {
                    (void)c.str();
                    if (c.ok && c.off < c.img.size()) {
                        const uint32_t dc = c.u32();
                        if (c.ok && dc == nodeCount && c.off + dc <= c.img.size()) {
                            dither.assign(c.img.data() + c.off, c.img.data() + c.off + dc);
                            c.off += dc;
                        }
                    }
                    // ... then the v7 visibility section (skip: u32 + bytes).
                    if (c.ok && c.off < c.img.size()) {
                        const uint32_t hc = c.u32();
                        if (c.ok && hc == nodeCount && c.off + hc <= c.img.size())
                            c.off += hc;
                        else if (c.ok)
                            c.ok = false;
                    }
                    // ... then the v8 camera pairs (node, camPakId).
                    if (c.ok && c.off < c.img.size()) {
                        const uint32_t camPairs = c.u32();
                        if (!c.ok || camPairs > 1024 * 1024)
                            c.ok = false;
                        else {
                            for (uint32_t ci = 0; ci < camPairs && c.ok; ++ci) {
                                const uint32_t n = c.u32(), id = c.u32();
                                camMap[n] = id;
                            }
                        }
                    }
                }
            }
        }
        if (!c.ok) {
            tool::out() << "    [truncated scene blob]\n";
            continue;
        }
        tool::out() << "    scene nodes=" << nodeCount << " lightLinks=" << lightMap.size()
                    << " camLinks=" << camMap.size() << ":\n";
        // Print mesh-bearing nodes + renamed/noLM/interesting ones. Full
        // 9k-node dumps drown the signal; the tour verify path greps this.
        // --dump-node <id> (repeatable) restricts to pinpoint ids and adds
        // the local translation.
        const bool pinpoint = !onlyNodes.empty();
        uint32_t shown = 0;
        for (uint32_t i = 0; i < nodeCount; ++i) {
            if (pinpoint && std::find(onlyNodes.begin(), onlyNodes.end(), i) == onlyNodes.end())
                continue;
            std::string nm;
            auto nit = nameMap.find(i);
            if (nit != nameMap.end() && nit->second < names.size())
                nm = names[nit->second];
            const bool hasMesh = meshMap.contains(i);
            const bool noLmFlag = i < noLm.size() && noLm[i] != 0;
            const bool ditherFlag = i < dither.size() && dither[i] != 0;
            auto lit = lightMap.find(i);
            const bool hasLight = lit != lightMap.end();
            auto cit = camMap.find(i);
            const bool hasCam = cit != camMap.end();
            if (!pinpoint && !hasMesh && !noLmFlag && !hasLight && !hasCam && !ditherFlag)
                continue;
            tool::out() << "      node " << i << " '" << nm << "' parent=" << parent[i];
            if (pinpoint) {
                tool::out() << " t=(" << localT[i * 3 + 0] << "," << localT[i * 3 + 1] << ","
                            << localT[i * 3 + 2] << ")";
                // Column magnitudes (scale) + the first column pair
                // (rotation read): enough to spot a lost/identity
                // root local without a full matrix print.
                const float* m = &localM[i * 16];
                tool::out() << " cols=(" << m[0] << "," << m[1] << "," << m[2] << "|" << m[4] << ","
                            << m[5] << "," << m[6] << "|" << m[8] << "," << m[9] << "," << m[10]
                            << ")";
            }
            if (hasMesh)
                tool::out() << " mesh=" << meshMap[i];
            auto mit = matMap.find(i);
            if (mit != matMap.end())
                tool::out() << " mat=" << mit->second;
            if (hasLight)
                tool::out() << " light=" << lit->second;
            if (hasCam)
                tool::out() << " cam=" << cit->second;
            if (noLmFlag)
                tool::out() << " noLM=1";
            if (ditherFlag)
                tool::out() << " dither=1";
            tool::out() << "\n";
            if (!pinpoint && ++shown > 200) {
                tool::out() << "      ... (truncated)\n";
                break;
            }
        }
    }
}

// (namespace paktool stays open through Run below; the helpers above
// and Run share it, so Args resolves unqualified.)

// Embed ONE validated shader blob (the shared core of the dir walk +
// the declared-list pack): reads `hostPath`, validates the SPIR-V
// magic, adds it as a Shader-kind blob under `vfsPath`.
bool PackShaderBlob(const std::string& hostPath,
                    const std::string& vfsPath,
                    tour::PakWriter& writer) {
    std::ifstream in(hostPath, std::ios::binary);
    if (!in) {
        tool::err() << "shader blob unreadable: " << hostPath << std::endl;
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    if (bytes.size() < 4 ||
        tour::DetectBytecode(bytes.data(), bytes.size()) != tour::Bytecode::Spirv) {
        tool::err() << "shader blob failed SPIR-V validation"
                       " (truncated or wrong backend?): "
                    << hostPath << std::endl;
        return false;
    }
    if (!writer.AddBlob(tour::PakAssetKind::Shader, vfsPath, std::move(bytes))) {
        tool::err() << "Shader AddBlob failed: " << vfsPath << std::endl;
        return false;
    }
    return true;
}

// The DECLARED-LIST pack (the build's authoritative compiled-output
// list): one HOST path per line; each file embeds under
// "content/shaders/<basename>". Packing the LIST (not a directory
// walk) is what keeps retired variants' stale .spv out of the
// package — the list is the single source of truth.
bool PackShaderList(const std::string& listPath, tour::PakWriter& writer) {
    std::ifstream in(listPath);
    if (!in) {
        tool::err() << "--shaders-list file not found: " << listPath << std::endl;
        return false;
    }
    size_t embedded = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // Blank + '#'-comment lines pass through (hand-editable).
        if (line.empty() || line[0] == '#')
            continue;
        const std::string name = std::filesystem::path(line).filename().generic_string();
        if (name.empty()) {
            tool::err() << "--shaders-list carries a bad row: " << line << std::endl;
            return false;
        }
        if (!PackShaderBlob(line, "content/shaders/" + name, writer))
            return false;
        ++embedded;
    }
    if (embedded == 0) {
        tool::err() << "--shaders-list packed nothing: " << listPath << std::endl;
        return false;
    }
    tool::out() << "Embedded " << embedded
                << " shader blob(s) from the"
                   " declared list "
                << listPath << "\n";
    return true;
}

// The SHADER PACK walk (the engine-shaders.pak mode — see
// Args::shaderDir): the recursive *.spv tree under `dir` embeds
// VERBATIM as Shader-kind blobs keyed "content/shaders/<relative>"
// (the path strings every consumer reads). Every file's SPIR-V magic
// is validated — a corrupt/truncated blob FAILS the pack here; the
// runtime's read-time validation is the second gate, never the only
// one. False + a printed reason on failure.
bool PackShaderTree(const std::string& dir, tour::PakWriter& writer) {
    size_t embedded = 0;
    std::error_code walkEc;
    if (!std::filesystem::is_directory(dir, walkEc)) {
        tool::err() << "--shaders dir not found: " << dir << std::endl;
        return false;
    }
    for (const std::filesystem::directory_entry& e :
         std::filesystem::recursive_directory_iterator(dir, walkEc)) {
        if (walkEc)
            break;
        std::error_code fe;
        if (!e.is_regular_file(fe))
            continue;
        if (e.path().extension().generic_string() != ".spv")
            continue;
        const std::string rel = std::filesystem::relative(e.path(), dir, fe).generic_string();
        if (fe || rel.empty()) {
            tool::err() << "shader path resolution failed: " << e.path().generic_string()
                        << std::endl;
            return false;
        }
        if (!PackShaderBlob(e.path().generic_string(), "content/shaders/" + rel, writer))
            return false;
        ++embedded;
    }
    if (embedded == 0) {
        tool::err() << "--shaders found no *.spv under " << dir << std::endl;
        return false;
    }
    tool::out() << "Embedded " << embedded << " shader blob(s) from " << dir << "\n";
    return true;
}

// Runs the pak assembly; returns the process exit code (byte-identical
// to the CLI run). See pak_tool.h — PakArgs mirrors the full CLI
// surface (the original lossy 6-field map is what this replaces).
int Run(const PakArgs& c) {
    Args args;
    args.contentDir = c.contentDir;
    args.inVfsList = c.inVfsList;
    args.inVfs = c.inVfs;
    args.tour = c.tour;
    args.worlds = c.worlds;
    const bool independent = !args.worlds.empty();
    if (independent) {
        if (!c.tour.empty() || !c.inVfsList.empty() || !c.ddgiPages.empty() ||
            !c.levelName.empty() || !c.mapFile.empty() || !c.terrainDir.empty()) {
            tool::err() << "Independent worlds require separate --world inputs with optional "
                           "--world-ddgi directories, without shared geometry, map or terrain\n";
            return 1;
        }
        std::set<uint64_t> ids;
        for (const auto& world : args.worlds) {
            if (world.name.empty() || world.tour.empty() ||
                !ids.insert(tour::SceneWorldId(world.name)).second) {
                tool::err() << "Empty or duplicate world: " << world.name << "\n";
                return 1;
            }
        }
        args.tour = args.worlds.front().tour; // shared export defaults and mode selection
    }
    args.mapFile = c.mapFile;
    args.registryDir = c.registryDir;
    args.outPak = c.outPak;
    args.dumpPak = c.dumpPak;
    args.dumpNodes = c.dumpNodes;
    args.dumpManifest = c.dumpManifest;
    args.verify = c.verify;
    args.compress = c.compress;
    args.lz4Accel = c.lz4Accel;
    args.meshopt = c.meshopt;
    args.overdraw = c.overdraw;
    args.autoKtx = c.autoKtx;
    args.ignoreVfs = c.ignoreVfs;
    args.levelName = c.levelName;
    args.terrainDir = c.terrainDir;
    args.sunAzimuth = c.sunAzimuth;
    args.sunElevation = c.sunElevation;
    args.sunIntensity = c.sunIntensity;
    args.skyIntensity = c.skyIntensity;
    args.sunColor = c.sunColor;
    args.giProbes = c.giProbes;
    args.ddgiPages = c.ddgiPages;
    if (!args.ddgiPages.empty() && args.tour.empty() && args.inVfsList.empty()) {
        tool::err() << "--ddgi-pages requires scene geometry or --tour\n";
        return 1;
    }
    args.contentSet = c.contentSet;
    args.excludeVfsPaths = c.excludeVfsPaths;
    args.soundIds = c.soundIds;
    args.schemaFiles = c.schemaFiles;
    args.shaderDir = c.shaderDir;
    args.shaderList = c.shaderList;

    // SHADER PACK mode (standalone): --shaders/--shaders-list alone +
    // --out-pak = the engine-owned engine-shaders.pak. No VFS, no
    // scene machinery — the validated walk, the write, the reader
    // self-check.
    if ((!args.shaderDir.empty() || !args.shaderList.empty()) && args.inVfsList.empty() &&
        args.tour.empty() && args.contentSet.empty() && args.terrainDir.empty() &&
        args.mapFile.empty()) {
        if (args.outPak.empty()) {
            tool::err() << "Required: --out-pak <host path>" << std::endl;
            return 1;
        }
        tour::PakWriter writer;
        writer.SetCompression(
            args.compress ? smvk::PakCompression::Lz4 : smvk::PakCompression::None, args.lz4Accel);
        if (!args.shaderDir.empty() && !PackShaderTree(args.shaderDir, writer))
            return 1;
        if (!args.shaderList.empty() && !PackShaderList(args.shaderList, writer))
            return 1;
        const std::vector<uint8_t> pak = writer.Finalize();
        const std::filesystem::path out(args.outPak);
        std::error_code ec;
        if (!out.parent_path().empty())
            std::filesystem::create_directories(out.parent_path(), ec);
        tour::io::StagedOutput output(out);
        if (ec || pak.empty() || !output.Write(pak.data(), pak.size()) || !output.Close()) {
            tool::err() << "Cannot write shader pak: " << args.outPak << std::endl;
            return 1;
        }
        // The self-check: re-open through the production reader (the
        // same CRC/TOC gate every runtime open runs). File-backed: read
        // only the header + footer + TOC, never the whole image.
        if (args.verify) {
            std::string verr;
            auto reader = tour::PakReader::OpenFile(output.Path().string(), verr);
            if (!reader) {
                tool::err() << "Verify: ::tour::PakReader rejected: " << verr << std::endl;
                return 1;
            }
            tool::out() << "Verify: " << reader->EntryCount() << " entries, "
                        << reader->BlobsOfKind(tour::PakAssetKind::Shader).size()
                        << " shader blob(s) read back OK\n";
        }
        if (!output.Publish()) {
            tool::err() << "Cannot publish shader pak: " << args.outPak << std::endl;
            return 1;
        }
        tool::out() << "Packed " << writer.EntryCount()
                    << " shader"
                       " blob(s) ("
                    << pak.size() << " B, compressed=" << writer.CompressedEntryCount() << ") -> "
                    << args.outPak << "\n";
        return 0;
    }

    // Read-only inspection path: no VFS, no cooking, no writes.
    if (!args.dumpPak.empty()) {
        std::string verr;
        auto reader = tour::PakReader::OpenFile(args.dumpPak, verr);
        if (!reader) {
            tool::err() << "::tour::PakReader rejected: " << verr << std::endl;
            return 1;
        }
        tool::out() << "Pak " << args.dumpPak << ": entries=" << reader->EntryCount()
                    << " meshes=" << reader->BlobsOfKind(tour::PakAssetKind::Mesh).size()
                    << " materials=" << reader->BlobsOfKind(tour::PakAssetKind::Material).size()
                    << " textures=" << reader->BlobsOfKind(tour::PakAssetKind::Texture).size()
                    << " lights=" << reader->BlobsOfKind(tour::PakAssetKind::Light).size()
                    << " cameras=" << reader->BlobsOfKind(tour::PakAssetKind::Camera).size()
                    << " scenes=" << reader->BlobsOfKind(tour::PakAssetKind::Scene).size()
                    << " gi=" << reader->BlobsOfKind(tour::PakAssetKind::Gi).size()
                    << " terrain=" << reader->BlobsOfKind(tour::PakAssetKind::Terrain).size()
                    << " levels=" << smvk::ListPakLevels(*reader).size() << "\n";
        {
            std::string lerr;
            auto scenes = smvk::ListPakScenes(*reader, &lerr);
            if (scenes.empty() && !lerr.empty())
                tool::err() << "Scene list failed: " << lerr << std::endl;
            for (size_t i = 0; i < scenes.size(); ++i)
                tool::out() << "  scene[" << i << "] '" << scenes[i].name
                            << "' nodes=" << scenes[i].nodes << "\n";
        }
        // Level detail: every level blob's name, scene key + sub-blob
        // list (kind + key + bytes) — the playable units this pak packs.
        for (const tour::PakTocEntry* e : smvk::ListPakLevels(*reader)) {
            smvk::LevelBlob lv;
            if (!smvk::ParseLevelBlob(reader->Payload(*e), lv)) {
                tool::err() << "  level '" << e->path << "' malformed\n";
                continue;
            }
            tool::out() << "  level '" << lv.name << "' (" << e->path << ", " << lv.subs.size()
                        << " sub-blob(s), scene='" << (lv.sceneKey.empty() ? "-" : lv.sceneKey)
                        << "'):\n";
            for (const smvk::LevelSubBlob& s : lv.subs)
                tool::out() << "    " << uint32_t(s.kind) << " " << s.key << " (" << s.size
                            << " B)\n";
        }
        DumpManifestFromPak(*reader, args.dumpNodes);
        return 0;
    }

    // The map-only packaging lane is a real SMP8 cooker path: no ::tour::WorldPage,
    // geometry import, Vulkan device, or local Scene is required.
    if (!args.mapFile.empty() && args.tour.empty() && args.inVfsList.empty() &&
        args.contentSet.empty() && args.terrainDir.empty() && args.shaderDir.empty() &&
        args.shaderList.empty()) {
        std::ifstream file(args.mapFile, std::ios::binary);
        if (!file) {
            tool::err() << "Cannot open map: " << args.mapFile << std::endl;
            return 1;
        }
        const std::string source((std::istreambuf_iterator<char>(file)),
                                 std::istreambuf_iterator<char>());
        tour::Map map;
        std::string error;
        if (!tour::ParseMap(source, map, error)) {
            tool::err() << "Map parse failed: " << error << std::endl;
            return 1;
        }
        tour::CompiledMapTiles compiled;
        if (!tour::CompileMapTilePlacements(map, compiled)) {
            tool::err() << "Map compile failed" << std::endl;
            return 1;
        }
        tour::PakWriter writer;
        writer.SetCompression(
            args.compress ? smvk::PakCompression::Lz4 : smvk::PakCompression::None, args.lz4Accel);
        if (!tour::AddMapTiles(writer, compiled)) {
            tool::err() << "Map tile packing failed" << std::endl;
            return 1;
        }
        const std::vector<uint8_t> bytes = writer.Finalize();
        std::filesystem::path dest(args.outPak);
        std::error_code ec;
        if (dest.has_parent_path())
            std::filesystem::create_directories(dest.parent_path(), ec);
        std::ofstream out(dest, std::ios::binary);
        if (!out || !out.write(reinterpret_cast<const char*>(bytes.data()),
                               static_cast<std::streamsize>(bytes.size()))) {
            tool::err() << "Map pak write failed: " << args.outPak << std::endl;
            return 1;
        }
        out.close();
        if (args.verify) {
            std::string verr;
            auto reader = tour::PakReader::OpenFile(args.outPak, verr);
            if (!reader) {
                tool::err() << "Map pak verify failed: " << verr << std::endl;
                return 1;
            }
            for (const auto& [cell, placements] : compiled.tiles) {
                std::vector<tour::CookedMapPlacement> decoded;
                if (!tour::ReadMapTile(*reader, {map.id, cell}, decoded) ||
                    decoded.size() != placements.size()) {
                    tool::err() << "Map tile verify failed at " << cell.x << "," << cell.z
                                << std::endl;
                    return 1;
                }
            }
        }
        tool::out() << "Packed Map " << map.id << " (" << compiled.tiles.size() << " tiles) into "
                    << args.outPak << "\\n";
        return 0;
    }

    const auto t0 = std::chrono::steady_clock::now();

    // VFS: cooker reads inputs through the same overlay rules as runtime.
    smvk::OverlayVfs vfs;
    vfs.Mount(std::make_shared<smvk::LooseBackend>(args.contentDir), 0, "content");

    smvk::MeshOptConfig opt;
    opt.enabled = args.meshopt;
    opt.overdrawThreshold = args.overdraw;
    // Assembly NEVER builds meshlets (the architectural rule): the
    // cooked sets ride the .geometry — BuildFromMeshAsset registers
    // them verbatim (see gltf.cpp's meshlet registration) and the pak
    // serializes what it loaded. No meshlet flag here, no inline build:
    // the artifact owns the table, the pak assembles it. (The brief
    // importMeshletCfg=true experiment was wrong twice over — it only
    // affected glTF-source imports that this path never takes, and
    // assembly deciding bake policy is exactly the bug class the
    // artifact/pipeline split exists to kill.)
    smvk::MeshletConfig importMeshletCfg;

    // Project cache (convention, no flag): explicit programmatic roots
    // (the editor's store) arrive via args.registryDir; bare CLI packs
    // join <contentDir>/.tourmaline when it already carries a cache.db
    // (never created here). Either way the registry accelerates texture
    // transcodes: hash-validated payloads serve from the registry on hit
    // and stage fresh ones on miss. A missing/locked/broken registry
    // degrades to plain processing — the pak output is byte-identical.
    std::unique_ptr<smvk::cache::CacheDb> registryDb;
    std::unique_ptr<smvk::cache::ArtifactStore> registryStore;
    std::unique_ptr<StoreArtifactCacheAdapter> registryAdapter;
    std::string registryRoot = args.registryDir; // explicit (editor/lib)
    bool registryDerived = false;
    if (registryRoot.empty()) {
        registryRoot = smvk::cache::ExistingRegistryRootFor(args.contentDir);
        registryDerived = !registryRoot.empty();
    }
    if (!registryRoot.empty()) {
        const std::string root = smvk::cache::EnsureRegistryRoot(registryRoot);
        if (!root.empty()) {
            registryDb = std::make_unique<smvk::cache::CacheDb>();
            std::string dbErr;
            if (registryDb->Open((std::filesystem::path(root) / "cache.db").generic_string(),
                                 dbErr)) {
                registryStore = std::make_unique<smvk::cache::ArtifactStore>(root, *registryDb);
                registryAdapter = std::make_unique<StoreArtifactCacheAdapter>(*registryStore);
                tool::out() << "Asset registry: " << root << (registryDerived ? " (derived)" : "")
                            << "\n";
            } else {
                tool::err() << "Registry db open failed (" << dbErr
                            << ") — cooking without acceleration\n";
                registryDb.reset();
            }
        } else {
            tool::err() << "Registry root unusable: " << registryRoot
                        << " — cooking without acceleration\n";
        }
    } else {
        tool::out() << "No project cache under " << args.contentDir
                    << "/.tourmaline — plain pack (no acceleration)\n";
    }
    SourceArtifactCache* artifactCache = registryAdapter ? registryAdapter.get() : nullptr;

    // Tour path: the doc IS the definition (root reference #0 = the
    // source glTF, inlined under the scene root exactly like the
    // editor binds it). No source resolution, no side imports — the
    // reference machinery builds the whole scene.
    std::vector<std::unique_ptr<tour::WorldPage>> scenePages;
    std::vector<std::string> sceneNames;
    // A partitioned legacy tour owns all its pages. Independent worlds each
    // own exactly one scene and one definition, in command-line order.
    std::vector<tour::Doc> definitions(independent ? args.worlds.size() : 1);

    if (!args.tour.empty()) {
        for (size_t wi = 0; wi < definitions.size(); ++wi) {
            auto& tour = definitions[wi];
            const auto& file = independent ? args.worlds[wi].tour : args.tour;
            // Load tour: the DEFINITION (root reference = the source glTF,
            // other references inline beneath it, commands replay on top).
            std::string terr;
            std::vector<std::string> twarn;
            if (!tour::LoadTour(file, tour, terr, &twarn)) {
                tool::err() << "Tour load failed: " << terr << std::endl;
                return 1;
            }
            for (auto& w : twarn)
                tool::err() << "Tour warning: " << w << std::endl;
            // PAK POLICY — NO NESTED SCENES: a reference whose source names
            // another .tour scene is the editor's prefab-authoring pattern
            // (bound at import, inlined by ApplySceneReferences). A pak
            // cooks ONE flat scene and must never silently flatten a scene
            // graph the author never sees flattened — duplicate the model
            // artifact instead (the `source -n <p> -p "<.geometry>"` verb,
            // or the recipe resolver rejects the plan first). Root and
            // non-root references are both covered: a .tour root means the
            // scene IS another scene, the same nesting one step up.
            for (const auto& ref : tour.references) {
                std::string src = ref.source;
                for (char& c : src)
                    c = char(std::tolower(static_cast<unsigned char>(c)));
                if (src.size() >= 5 && src.compare(src.size() - 5, 5, ".tour") == 0) {
                    tool::err() << "Tour rejected: "
                                << (ref.root ? "the ROOT reference"
                                             : "reference '" + ref.name + "'")
                                << " names another scene ('" << ref.source
                                << "') — paks cook ONE flat scene;"
                                   " reference the model artifact (.geometry)"
                                   " directly"
                                << std::endl;
                    return 1;
                }
            }
            // The tour's root reference doubles as the artifact identity when
            // the positional list is empty (the "Cooked <identity> -> ..." log
            // + BakeStems: bake logicals key on the SCENE stem, so
            // scene-keyed bake files survive differently-named out paks).
            if (args.inVfs.empty() && !tour.references.empty())
                args.inVfs = tour.references[0].source;
            // Export settings (the cook-block REPLACEMENT): the scene's
            // exportSettings NODE. Read straight off the doc's command list
            // (ExportSettingsFromDoc) — the merge must land before the
            // definition build below; the replay consumes the SAME lines, so
            // the results agree by construction. Only the pak-relevant
            // fields merge here (meshopt/autoKtx); CLI flags win.
            if (wi == 0) {
                ::tour::SceneExportSettings es{};
                std::string esWarn;
                const bool haveEs = tour::ExportSettingsFromDoc(tour, es, &esWarn);
                if (haveEs) {
                    auto use = [&](const char* key, auto& dst, auto val) {
                        if (!args.explicitSet.contains(key)) {
                            dst = val;
                            tool::out() << "Tour cook default: " << key << "\n";
                        }
                    };
                    use("meshopt", args.meshopt, es.meshopt);
                    use("autoKtx", args.autoKtx, es.autoKtx);
                }
                if (!esWarn.empty())
                    tool::err() << "Tour exportSettings: " << esWarn << std::endl;
                // ignoreVfs: CLI pin wins; else the node's default (-1 unset).
                // On = the loose VFS bake-file discovery below stays OFF (the
                // minimal-pak switch — everything else embeds by path).
                if (args.ignoreVfs < 0)
                    args.ignoreVfs = es.ignoreVfs ? 1 : 0;
                // NOTE: no sun/sky keys — the env blocks (env.default.* /
                // env.n.*, applied by ApplyTourToCluster into the cluster
                // scene) are the sun/sky of record for every stage (see
                // EnvForBake).
            }
            // DEFINITION BUILD — identical to the editor: empty scene root,
            // then the reference bind (root reference #0 imports the source
            // glTF under the scene root; the rest inline beneath it), then
            // the command replay. HOST-path resolution (vfs = nullptr) so
            // absolute and CWD-relative sources resolve exactly like the
            // editor session that authored the tour (the cooker inherits
            // the editor's working directory).
            {
                auto cluster = std::make_unique<tour::WorldPage>(nullptr);
                cluster->SetOfflineMode(true);
                // Names are authoring-only and absent from pak blobs. Only omit
                // them for name-independent tours: commands/overrides can use
                // names for verification, renaming or regex addressing.
                cluster->m_hierarchy.namesStripped =
                    tour.commands.empty() && tour.overrides.empty();
                cluster->m_hierarchy.skipGpuSceneChangeJournal = true;
                addNode(cluster->m_hierarchy, -1, 0); // empty scene root
                // Partitioned-family part clusters (P1): appended beside the main
                // cluster and serialized as additional scene blobs.
                std::vector<std::unique_ptr<tour::WorldPage>> partPages;
                std::vector<std::string> partNames;
                const auto referenceBindStart = std::chrono::steady_clock::now();
                if (!tour.references.empty()) {
                    const std::string ownerBase = smvk::vfs::BaseDir(tour.references[0].source);
                    const size_t applied =
                        ApplySceneReferences(*cluster,
                                             tour,
                                             ownerBase,
                                             nullptr,
                                             nullptr,
                                             nullptr /* HOST bind — editor parity */,
                                             opt,
                                             importMeshletCfg,
                                             0,
                                             nullptr,
                                             nullptr,
                                             nullptr,
                                             args.autoKtx,
                                             tour.fileNodes.empty() ? nullptr : &tour.fileNodes,
                                             artifactCache,
                                             nullptr,
                                             nullptr,
                                             /*contentRoot=*/args.contentDir,
                                             &partPages,
                                             &partNames);
                    tool::out() << "Definition: bound " << applied << " reference subtree(s) ("
                                << tour.references.size() << " top-level, " << partPages.size()
                                << " partitioned part cluster(s))\n";
                }
                const auto referenceBindEnd = std::chrono::steady_clock::now();
                tool::out()
                    << "[CookProfile] reference bind "
                    << std::chrono::duration<double>(referenceBindEnd - referenceBindStart).count()
                    << "s\n";
                // Texture-asset POOL imports (ordered; see the tour's
                // textureAsset records): replayed BEFORE the material records
                // (a material tex ref or a light cookie naming a .texture must
                // find its pool entry — the shared ImportTextureAssetToCluster,
                // cook mode: no GPU). A failed import FAILS the cook loudly
                // (the cookie would otherwise resolve empty and cook a
                // wrong-texture pak).
                for (const auto& ta : tour.textureAssets) {
                    // Resolve: project-relative records against --content-dir
                    // FIRST (same convention as materialAsset records), then
                    // as-is for absolute/out-of-project records.
                    namespace fs = std::filesystem;
                    fs::path hp;
                    std::error_code ec;
                    if (!args.contentDir.empty())
                        hp = fs::path(args.contentDir) / ta.path;
                    if (hp.empty() || !fs::exists(hp, ec))
                        hp = fs::path(ta.path);
                    if (!fs::exists(hp, ec)) {
                        tool::err()
                            << "Tour textureAsset not found: '" << ta.path
                            << "' (under --content-dir '" << args.contentDir << "', then as-is)\n";
                        return 1;
                    }
                    std::string imErr;
                    if (smvk::assets::ImportTextureAssetToCluster(
                            *cluster, hp, nullptr, imErr, false, nullptr, ta.path)
                            .empty()) {
                        tool::err() << "Tour textureAsset import failed: '" << ta.path
                                    << "': " << imErr << "\n";
                        return 1;
                    }
                }
                if (!tour.textureAssets.empty())
                    tool::out() << "Definition: imported " << tour.textureAssets.size()
                                << " texture asset(s)\n";
                // ::tour::Material-asset POOL imports (ordered; see the tour's
                // materialAsset records): the editor session minted these into
                // the cluster pool beyond the reference-bound materials, and the
                // tour's assignMaterial/-m indices were recorded against that
                // pool — replay the records in order (the record order IS the
                // pool order) so the indices resolve exactly as authored. The
                // shared import is the same path the editor ran
                // (ImportMaterialAssetToCluster, cook mode: no GPU). A failed
                // import shifts every later index — FAIL the cook loudly
                // instead of cooking a wrong-material pak.
                for (const auto& ma : tour.materialAssets) {
                    if (ma.editorDefault) {
                        smvk::assets::EnsureClusterDefaultMaterial(*cluster);
                        continue;
                    }
                    // Resolve: project-relative records against --content-dir
                    // FIRST (the record's in-project convention — as-is/CWD would
                    // hit the BUNDLED content tree over the project for same-named
                    // sources), then as-is for absolute/out-of-project records.
                    namespace fs = std::filesystem;
                    fs::path hp;
                    std::error_code ec;
                    if (!args.contentDir.empty())
                        hp = fs::path(args.contentDir) / ma.path;
                    if (hp.empty() || !fs::exists(hp, ec))
                        hp = fs::path(ma.path);
                    if (!fs::exists(hp, ec)) {
                        tool::err()
                            << "Tour materialAsset not found: '" << ma.path
                            << "' (under --content-dir '" << args.contentDir << "', then as-is)\n";
                        return 1;
                    }
                    std::string imErr;
                    if (smvk::assets::ImportMaterialAssetToCluster(*cluster, hp, nullptr, imErr)
                            .empty()) {
                        tool::err() << "Tour materialAsset import failed: '" << ma.path
                                    << "': " << imErr << "\n";
                        return 1;
                    }
                }
                if (!tour.materialAssets.empty())
                    tool::out() << "Definition: imported " << tour.materialAssets.size()
                                << " material asset(s)\n";
                std::vector<std::string> rwarn;
                std::string rerr;
                const auto replayStart = std::chrono::steady_clock::now();
                if (!tour::ApplyTourToCluster(*cluster, tour, &rwarn, &rerr)) {
                    tool::err() << "Tour replay failed: " << rerr << std::endl;
                    return 1;
                }
                tool::out() << "[CookProfile] tour replay "
                            << std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                             replayStart)
                                   .count()
                            << "s\n";
                for (auto& w : rwarn)
                    tool::err() << "Tour replay warning: " << w << std::endl;
                tool::out() << "Tour replayed: " << tour.commands.size() << " commands from "
                            << file << "\n";
                if (independent && !partPages.empty()) {
                    tool::err() << "Partitioned families require a separate pak: " << file << "\n";
                    return 1;
                }
                sceneNames.push_back(independent ? args.worlds[wi].name : "scene");
                if (independent)
                    cluster->independentWorldStem = tour::SceneBakeStem(sceneNames.back());
                scenePages.push_back(std::move(cluster));
                for (size_t pi = 0; pi < partPages.size(); ++pi) {
                    sceneNames.push_back(pi < partNames.size()
                                             ? partNames[pi]
                                             : ("scene_part" + std::to_string(pi)));
                    scenePages.push_back(std::move(partPages[pi]));
                }
            }
        }
    } else {
        // No tour: ARTIFACT cook — the POSITIONAL artifact list (the
        // ALREADY-PROCESSED .geometry blobs; the MeshImporter/import.exe
        // output). glTF is IMPORT-ONLY and never cooks (the old
        // GltfToClusterFromVfs in-cook glTF import is GONE): open/drop
        // the .gltf in the editor (derive-if-stale) or run import.exe,
        // then cook the .geometry. Each artifact carries the ONE derived
        // scene (the source import's default scene) — no multi-scene
        // fan-out, no --scene-index; the pak cooks ALL listed artifacts.
        // Resolve + read each .geometry through the VFS (the runtime
        // content abstraction — loose files today; pak-embedded /
        // patched artifacts land through the same reads later).
        for (const std::string& inVfs : args.inVfsList) {
            std::string artPath = smvk::NormalizeAssetUri(inVfs).Str();
            if (artPath.empty())
                artPath = inVfs; // host-style path (as-is)
            auto artBytes = vfs.TryRead(artPath);
            if (!artBytes || artBytes->empty()) {
                tool::err() << "Artifact read failed: '" << inVfs
                            << "' not in VFS (want the derived .geometry — import "
                               "the source glTF first: import.exe / the editor's "
                               "MeshImporter)"
                            << std::endl;
                return 1;
            }
            smvk::assets::MeshAsset meshAsset;
            std::string aerr;
            if (!smvk::assets::LoadMeshAssetBytes(
                    artBytes->data(), artBytes->size(), meshAsset, aerr)) {
                tool::err() << "Artifact parse failed: '" << inVfs << "': " << aerr
                            << " (re-import the source glTF — "
                               "the MeshImporter overwrites the artifacts)"
                            << std::endl;
                return 1;
            }
            // The cooked manifest (<stem>.cooked beside the blob): proof
            // cook.exe baked THIS artifact and wrote the cooked blobs
            // back. Missing = never cooked (run cook.exe); artifact
            // newer than the manifest = re-derived/touched after the
            // cook (import.exe --force invalidates cooking — rerun
            // cook.exe). Pak never bakes, so this is a hard error.
            {
                std::string stem = smvk::vfs::FileName(artPath);
                const size_t mdot = stem.rfind(".geometry");
                const size_t mdotLegacy = stem.rfind(".mesh");
                if (mdot != std::string::npos)
                    stem = stem.substr(0, mdot);
                else if (mdotLegacy != std::string::npos)
                    stem = stem.substr(0, mdotLegacy);
                const std::string manRel =
                    smvk::vfs::Join(smvk::vfs::BaseDir(artPath), stem + ".cooked");
                if (auto manBytes = vfs.TryRead(manRel); !manBytes || manBytes->empty()) {
                    tool::err() << "Artifact not cooked: '" << inVfs << "' has no '" << manRel
                                << "' (run cook.exe "
                                   "on the artifact first — pak.exe assembles "
                                   "cooked artifacts only)"
                                << std::endl;
                    return 1;
                }
                std::error_code ec1, ec2;
                const auto artTime = std::filesystem::last_write_time(
                    std::filesystem::path(args.contentDir) / artPath, ec1);
                const auto manTime = std::filesystem::last_write_time(
                    std::filesystem::path(args.contentDir) / manRel, ec2);
                if (!ec1 && !ec2 && artTime > manTime) {
                    tool::err() << "Artifact stale: '" << inVfs << "' is newer than its '" << manRel
                                << "' (re-derived after the cook — rerun cook.exe)" << std::endl;
                    return 1;
                }
            }
            // The manifest (<stem>.gltf.meta beside the blob): the
            // .material file table the artifact build resolves.
            smvk::assets::AssetManifest meshManifest;
            {
                std::string stem = smvk::vfs::FileName(artPath);
                const size_t mdot = stem.rfind(".geometry");
                const size_t mdotLegacy = stem.rfind(".mesh");
                if (mdot != std::string::npos)
                    stem = stem.substr(0, mdot);
                else if (mdotLegacy != std::string::npos)
                    stem = stem.substr(0, mdotLegacy);
                const std::string metaRel = stem + ".gltf.meta";
                if (auto metaBytes =
                        vfs.TryRead(smvk::vfs::Join(smvk::vfs::BaseDir(artPath), metaRel))) {
                    if (!metaBytes->empty()) {
                        std::string merr;
                        smvk::assets::LoadAssetManifestText(
                            std::string(metaBytes->begin(), metaBytes->end()), meshManifest, merr);
                    }
                }
            }
            auto readSibling = [&](const std::string& file) -> std::optional<std::vector<uint8_t>> {
                const std::string p = smvk::vfs::Join(smvk::vfs::BaseDir(artPath), file);
                if (vfs.Exists(p))
                    return vfs.TryRead(p);
                return std::nullopt;
            };
            // NOTE: heap-allocated — ::tour::WorldPage embeds multi-MB pool arrays
            // and must never live on the (1MB) thread stack. Cook mode =
            // GPU-free: CPU geometry + retained uploads only, textures
            // are minted cook ids.
            auto cluster = std::make_unique<tour::WorldPage>(nullptr);
            cluster->SetOfflineMode(true);
            // Direct artifact assembly has no .tour name-addressed replay.
            cluster->m_hierarchy.namesStripped = true;
            cluster->m_hierarchy.skipGpuSceneChangeJournal = true;
            addNode(cluster->m_hierarchy, -1, 0); // empty scene root (editor parity)
            const std::string baseDir = smvk::vfs::BaseDir(artPath);
            auto texSrc = std::make_shared<VfsTextureSource>(&vfs, baseDir);
            const size_t built = BuildFromMeshAsset(*cluster,
                                                    nullptr,
                                                    meshAsset,
                                                    meshManifest,
                                                    artPath,
                                                    0,
                                                    texSrc,
                                                    args.autoKtx,
                                                    artifactCache,
                                                    readSibling);
            if (built == 0) {
                tool::err() << "Artifact build failed: '" << inVfs
                            << "' built 0 nodes (degenerate/empty — re-import "
                               "the source glTF)"
                            << std::endl;
                return 1;
            }
            {
                size_t nDir = 0, nPoint = 0, nSpot = 0;
                cluster->lights.forEachHandle([&](tour::WorldPageLightHandle h) {
                    const ::tour::SceneLight* l = cluster->lights.get(h);
                    if (!l)
                        return;
                    if (l->type == ::tour::SceneLight::Type::Directional)
                        ++nDir;
                    else if (l->type == ::tour::SceneLight::Type::Spot)
                        ++nSpot;
                    else
                        ++nPoint;
                });
                tool::out() << "Artifact built: " << built << " nodes, "
                            << cluster->lights.numObjects() << " lights"
                            << " (dir=" << nDir << " point=" << nPoint << " spot=" << nSpot
                            << ", links=" << cluster->m_hierarchy.tables.lights.size() << ")\n";
            }
            tool::out() << "Cooking artifact: '" << inVfs << "'\n";
            sceneNames.push_back("");
            scenePages.push_back(std::move(cluster));
        }
    } // close else block for the artifact path
    // Tour-bound artifacts carry the same cook contract (the artifact-loop
    // check above does not see them): every source artifact behind the
    // replayed cluster must have its <stem>.cooked manifest, and no
    // artifact may be newer than it. URIs key the check (file parts).
    if (!args.tour.empty()) {
        std::unordered_set<std::string> files;
        for (auto& sc : scenePages) {
            for (const ::tour::MeshRow& row : sc->m_hierarchy.tables.meshes) {
                const auto h = sc->staticMeshes.getHandle(row.mesh);
                if (!h.valid())
                    continue;
                const auto uri = sc->GetMeshUri(h);
                if (!uri.empty())
                    files.insert(smvk::AssetFilePart(uri));
            }
        }
        for (const std::string& file : files) {
            std::string stem = smvk::vfs::FileName(file);
            if (const size_t mdot = stem.rfind(".geometry"); mdot != std::string::npos)
                stem = stem.substr(0, mdot);
            const std::string manRel = smvk::vfs::Join(smvk::vfs::BaseDir(file), stem + ".cooked");
            if (auto manBytes = vfs.TryRead(manRel); !manBytes || manBytes->empty()) {
                tool::err() << "Tour source not cooked: '" << file << "' has no '" << manRel
                            << "' (run cook.exe "
                               "--tour first — pak.exe assembles cooked "
                               "artifacts only)"
                            << std::endl;
                return 1;
            }
            std::error_code ec1, ec2;
            const auto artTime = std::filesystem::last_write_time(
                std::filesystem::path(args.contentDir) / file, ec1);
            const auto manTime = std::filesystem::last_write_time(
                std::filesystem::path(args.contentDir) / manRel, ec2);
            if (!ec1 && !ec2 && artTime > manTime) {
                tool::err() << "Tour source stale: '" << file << "' is newer than its '" << manRel
                            << "' (re-derived after the cook — rerun cook.exe "
                               "--tour)"
                            << std::endl;
                return 1;
            }
        }
    }
    // ---------------------------------------------------------------------------
    // EXPLICIT ANIMATION REFERENCES + the embedded clips (the
    // self-contained anim pipeline): every source artifact behind the
    // clusters may carry .tourAnim clips — the importer's gltf.meta
    // manifest lists them as anim.<idx> rows beside the .geometry. The
    // pak RECORDS the clip VFS paths on every cluster whose meshes come
    // from that artifact (scene.animClipRefs — the scene blob's trailing
    // ref section) and EMBEDS the clip files as Anim-kind blobs at the
    // same paths (the .cubemanifest text-in-a-Texture-payload pattern:
    // ::tour::PakBackend serves by path, so the runtime's mounted pak resolves
    // the refs with no loose files). The old runtime discovery enumerated
    // the loose demo/ dir for '<stem>.anim*' — a pak that depended on
    // loose files for its own skinning.
    // ---------------------------------------------------------------------------
    std::vector<std::pair<std::string, std::vector<uint8_t>>> animBlobs;
    {
        std::map<std::string, std::vector<tour::WorldPage*>> byArtifact;
        for (auto& sc : scenePages) {
            std::unordered_set<std::string> files;
            for (const ::tour::MeshRow& row : sc->m_hierarchy.tables.meshes) {
                const auto h = sc->staticMeshes.getHandle(row.mesh);
                if (!h.valid())
                    continue;
                const auto uri = sc->GetMeshUri(h);
                if (!uri.empty())
                    files.insert(smvk::AssetFilePart(uri));
            }
            for (const std::string& file : files)
                byArtifact[file].push_back(sc.get());
        }
        for (const auto& [file, artClusters] : byArtifact) {
            std::string stem = smvk::vfs::FileName(file);
            if (const size_t mdot = stem.rfind(".geometry"); mdot != std::string::npos)
                stem = stem.substr(0, mdot);
            const std::string metaRel =
                smvk::vfs::Join(smvk::vfs::BaseDir(file), stem + ".gltf.meta");
            auto metaBytes = vfs.TryRead(metaRel);
            if (!metaBytes || metaBytes->empty())
                continue; // no manifest beside the blob: no anims recorded
            smvk::assets::AssetManifest manifest;
            std::string merr;
            if (!smvk::assets::LoadAssetManifestText(
                    std::string(metaBytes->begin(), metaBytes->end()), manifest, merr))
                continue;
            for (const smvk::assets::AssetEntry& e : manifest.entries) {
                if (e.kind != smvk::assets::AssetKind::Anim || e.file.empty())
                    continue;
                const std::string animVfs = smvk::vfs::Join(smvk::vfs::BaseDir(file), e.file);
                // Stamp the ref on every cluster of this artifact (the
                // runtime attaches to the first SKELETON cluster; refs on
                // the others are inert bookkeeping).
                for (tour::WorldPage* c : artClusters) {
                    auto& refs = c->m_hierarchy.animClipRefs;
                    if (std::find(refs.begin(), refs.end(), animVfs) == refs.end())
                        refs.push_back(animVfs);
                }
                // Embed ONCE (dedup across artifacts/scenes): the clip
                // file rides as an Anim-kind blob (raw text).
                bool seen = false;
                for (const auto& [p, b] : animBlobs)
                    if (p == animVfs) {
                        seen = true;
                        break;
                    }
                if (seen)
                    continue;
                std::vector<uint8_t> bytes = ReadLooseBakeFile(args.contentDir, animVfs);
                if (bytes.empty()) {
                    tool::err() << "anim clip missing (ref recorded, NOT"
                                   " embedded — the pak needs the loose file): '"
                                << animVfs << "' under --content-dir '" << args.contentDir << "'\n";
                    continue;
                }
                animBlobs.emplace_back(animVfs, std::move(bytes));
                tool::out() << "Anim clip recorded + embedded: " << animVfs << " ("
                            << artClusters.size() << " cluster(s))\n";
            }
        }
    }
    // Baked placement sidecars (<familyStem>.baked_placement_cooked beside each
    // .geometry family): the cooked PointInstancer cloud. Read + embed as
    // BakedPlacement-kind blobs at the FAMILY sidecar path (one per family, not
    // per partition part — split families carry one sidecar referencing surfaces
    // across all parts). Both the positional artifact list AND the tour's source
    // references contribute families (a tour cook has an empty artifact list).
    std::vector<std::pair<std::string, std::vector<uint8_t>>> bakedPlacementBlobs;
    std::set<std::string> bakedFamilies; // dedupe family sidecar paths
    auto embedFamily = [&](const std::string& geometryPath) {
        std::string artPath = smvk::NormalizeAssetUri(geometryPath).Str();
        if (artPath.empty())
            artPath = geometryPath;
        std::string stem = smvk::vfs::FileName(artPath);
        if (const size_t mdot = stem.rfind(".geometry"); mdot != std::string::npos)
            stem = stem.substr(0, mdot);
        // Family stem: strip a trailing "_partN" (partitioned families) — the
        // sidecar is named after the LOGICAL family, not the part artifact.
        if (const size_t up = stem.rfind("_part"); up != std::string::npos) {
            const std::string tail = stem.substr(up + 5);
            bool allDigits = !tail.empty();
            for (char c : tail)
                allDigits = allDigits && (c >= '0' && c <= '9');
            if (allDigits)
                stem = stem.substr(0, up);
        }
        const std::string sidecarVfs =
            smvk::vfs::Join(smvk::vfs::BaseDir(artPath), stem + ".baked_placement_cooked");
        if (!bakedFamilies.insert(sidecarVfs).second)
            return;
        std::vector<uint8_t> bytes = ReadLooseBakeFile(args.contentDir, sidecarVfs);
        if (bytes.empty())
            return; // no baked placement cooked for this family
        bakedPlacementBlobs.emplace_back(sidecarVfs, std::move(bytes));
        tool::out() << "Baked placement embedded: " << sidecarVfs << "\n";
    };
    for (const std::string& inVfs : args.inVfsList)
        embedFamily(inVfs);
    for (const auto& tour : definitions) {
        for (const auto& ref : tour.references) {
            if (ref.root ? !independent : !ref.asset)
                continue;
            embedFamily(ref.source);
        }
    }
    // ---------------------------------------------------------------------------
    // COOKED STATIC FLAGS (the authored/preserved static pipeline): a
    // cluster with NO skeleton and NO recorded anim refs never animates —
    // the pak stamps its scene root static HERE (the cooked pak then
    // carries staticRoots and the runtime honors them instead of
    // inventing the marks viewer-side). Skeleton clusters and clusters
    // with anim refs stay dynamic (the animation driver owns their
    // transforms); AUTHORED static marks (editor/tour ::tour::MarkSubtreeStatic —
    // the derivation's staticRoot bits already replayed into these
    // scenes) are preserved verbatim — the stamp only fills the
    // no-marks-at-all case, never overrides an authored mark.
    // ---------------------------------------------------------------------------
    size_t staticMarked = 0;
    for (auto& sc : scenePages) {
        tour::WorldPage& c = *sc;
        if (c.m_hierarchy.hierarchy.empty())
            continue;
        const bool hasAuthoredMarks =
            c.m_hierarchy.staticRoot.size() == c.m_hierarchy.hierarchy.size() &&
            std::any_of(c.m_hierarchy.staticRoot.begin(),
                        c.m_hierarchy.staticRoot.end(),
                        [](uint8_t v) { return v != 0; });
        if (hasAuthoredMarks)
            continue; // authored: preserve verbatim
        if (c.hasSkeleton || !c.m_hierarchy.animClipRefs.empty())
            continue; // animated content: stays dynamic
        ::tour::MarkSubtreeStatic(c.m_hierarchy, 0);
        ++staticMarked;
    }
    if (staticMarked)
        tool::out() << "Static marks cooked: " << staticMarked
                    << " page root(s) frozen (no skeleton, no anim refs)\n";
    // Import phase finished: commit any staged registry artifacts (one
    // pak grow per touched class). Flush failure loses acceleration
    // only — staged bytes were already used in the import.
    if (registryStore && registryStore->StagedCount() > 0) {
        const size_t staged = registryStore->StagedCount();
        std::string flushErr;
        if (registryStore->Flush(flushErr))
            tool::out() << "Asset registry: " << staged << " texture artifact(s) flushed\n";
        else
            tool::err() << "Registry flush failed: " << flushErr
                        << " (staged stands; the pak output is unaffected)\n";
    }

    std::vector<std::pair<std::string, std::vector<uint8_t>>> giBlobs;
    std::map<std::string, std::vector<uint8_t>> worldBakePaths;
    for (const auto& world : args.worlds)
        if (!world.ddgiPages.empty() &&
            !StageDdgiPages(world.ddgiPages, tour::SceneBakeStem(world.name), giBlobs))
            return 1;
    if (!args.ddgiPages.empty() &&
        !StageDdgiPages(
            args.ddgiPages, std::filesystem::path(args.outPak).stem().generic_string(), giBlobs))
        return 1;

    // THE PAK GATE + the record-bound GI embed (Engine/GI/bake_inputs.h —
    // the invalidation model). Every baked-GI artifact the scene binds
    // (the world field, each convex volume, the cubemap capture set) is
    // FRESHNESS-CHECKED against the CURRENTLY replayed scene before it
    // can enter the pak: the gate recomputes each unit's bake-input hash
    // (env + static lights + the geometry merkle + the unit def + the
    // canonical config) and REFUSES on a mismatch or a hashless record —
    // an unverifiable bake is a stale bake, and stale lighting must
    // NEVER ride into a pak silently (the incident: ten-day-old daylight
    // cubemaps embedding into a dusk-cooked pak). A refusal fails the
    // pak (exit 1): re-bake (the editor's Bake GI / the cook's --cubemap
    // stage) before packing.
    // ---------------------------------------------------------------------------
    if (args.ignoreVfs <= 0) {
        std::set<std::string> embeddedGi;
        for (size_t wi = 0; wi < definitions.size(); ++wi) {
            auto ownedPages = std::span(scenePages);
            if (independent)
                ownedPages = ownedPages.subspan(wi, 1);
            // The canonical config: the tour's exportSettings node (the
            // authoring surface — the gate re-derives exactly what an
            // un-flagged bake derives; CLI-overridden bakes mismatch by
            // design).
            ::tour::SceneExportSettings esNode{};
            tour::ExportSettingsFromDoc(definitions[wi], esNode, nullptr);
            // A legacy partitioned tour shares its root bindings with its parts.
            tour::WorldPage* gateCluster = ownedPages.empty() ? nullptr : ownedPages.front().get();
            bool gateFailed = false;
            auto gateRefuse = [&](const std::string& what, const std::string& detail) {
                tool::err() << "STALE BAKE REFUSED: " << what << " — " << detail
                            << "\n  Re-bake (Bake GI / cook --cubemap) before "
                               "packing; the pak is NOT written.\n";
                gateFailed = true;
            };
            // The gate's component hashes (the refuse lines name the
            // diverging side — env / lights / grid — so an asymmetry is
            // diagnosable from the log alone).
            auto diagParts = [&](const tour::WorldPage& c, const tour::BakeCellGrid& diag) {
                return "env=" + tour::BakeEnvHash(c.m_hierarchy) +
                       " lights=" + tour::BakeLightsHash(c) + " grid=" + diag.root + " (" +
                       std::to_string(diag.meshCount) + " meshes, " +
                       std::to_string(diag.cells.size()) + " cells)";
            };
            tour::BakeCellGrid grid;
            bool gridBuilt = false;
            auto ensureGrid = [&]() -> const tour::BakeCellGrid& {
                if (!gridBuilt) {
                    if (gateCluster)
                        grid = tour::BuildBakeCellGrid(*gateCluster);
                    gridBuilt = true;
                }
                return grid;
            };

            // Bound payloads embed ONCE (multi-scene paks: every cluster's
            // scene carries the same tour bindings — the dedup keeps AddBlob
            // one entry per path), bindings register PER CLUSTER (the union
            // registry dedups again downstream).
            auto embedGi = [&](const std::string& vfsPath, const char* what) -> bool {
                if (vfsPath.empty())
                    return false;
                // Record membership even when two worlds share the same bytes.
                // Keep canonical paths for catalog reads and manifest references.
                if (independent) {
                    auto& paths = worldBakePaths[gateCluster->independentWorldStem];
                    paths.insert(paths.end(), vfsPath.begin(), vfsPath.end());
                    paths.push_back(0);
                }
                if (!embeddedGi.insert(vfsPath).second)
                    return true; // already embedded: the dedup no-op
                std::vector<uint8_t> bytes = ReadLooseBakeFile(args.contentDir, vfsPath);
                if (bytes.empty()) {
                    tool::err() << "bound " << what << " '" << vfsPath
                                << "' unreadable — not embedded\n";
                    return false;
                }
                giBlobs.emplace_back(vfsPath, std::move(bytes));
                return true;
            };

            if (gateCluster) {
                const auto& sn = gateCluster->m_hierarchy;
                // ---- ::tour::World field (giAsset kind world): RETIRED ------------
                // The runtime stopped loading the .sggi octree (stage 1 of
                // the retirement plan); stage 2 stops
                // REQUIRING the artifact. The pak neither embeds nor
                // freshness-gates the world bake anymore: an authored tour's
                // legacy world record (stamped when the scene was baked
                // against the old pipeline) is acknowledged + ignored — a
                // fresh project cooks volumes-only with no .sggi demand, and
                // OLD .sggi files left on disk simply never embed (nothing
                // reads them). Per-volume .givolume bakes + the cubemap sets
                // below keep their full freshness gates.
                if (!sn.giWorldSource.empty()) {
                    tool::out() << "::tour::World field '" << sn.giWorldSource
                                << "' record ignored (the .sggi octree is retired at"
                                   " runtime — not embedded, not freshness-gated)\n";
                }
                // ---- GI volumes (giAsset kind givolume) ----
                for (const ::tour::GiVolumeRow& row : sn.tables.giVolumes) {
                    const ::tour::NodeId node = row.node;
                    const ::tour::SceneGiVolume& def = row.volume;
                    if (def.bakeSource.empty())
                        continue; // authored but never baked: embeds nothing
                    const std::string fresh =
                        node < sn.globalTransform.size()
                            ? tour::GiVolumeBakeUnitHash(
                                  ensureGrid(),
                                  *gateCluster,
                                  def,
                                  sn.globalTransform[node],
                                  tour::CanonicalGiVolumeCfgHash(esNode.maskTransmission))
                            : std::string();
                    if (def.bakeInputHash.empty())
                        gateRefuse("the GI volume '" + def.bakeSource + "'",
                                   "the record carries NO bake-input hash (a "
                                   "pre-invalidation bake)");
                    else if (fresh != def.bakeInputHash)
                        gateRefuse("the GI volume '" + def.bakeSource + "'",
                                   "the scene changed since the bake; recorded=" +
                                       def.bakeInputHash + " fresh=" + fresh + "; gate " +
                                       diagParts(*gateCluster, ensureGrid()));
                    else if (embedGi(def.bakeSource, "GI-volume bake"))
                        for (auto& sc : ownedPages)
                            sc->RegisterGiBinding(tour::GiBinding::Kind::GiVolume, def.bakeSource);
                }
                // ---- The cubemap capture set (giAsset kind captures) ----
                if (!sn.giCapturesSource.empty()) {
                    const std::string manifestVfs = sn.giCapturesSource;
                    std::vector<uint8_t> manifestBytes =
                        ReadLooseBakeFile(args.contentDir, manifestVfs);
                    if (manifestBytes.empty()) {
                        gateRefuse("the capture set '" + manifestVfs + "'",
                                   "the bound manifest is unreadable");
                    } else {
                        std::string mErr;
                        std::vector<smvk::CubemapManifestEntry> rows;
                        const std::string_view text(
                            reinterpret_cast<const char*>(manifestBytes.data()),
                            manifestBytes.size());
                        if (!smvk::CubemapManifestParse(text, rows, mErr)) {
                            gateRefuse("the capture set '" + manifestVfs + "'",
                                       "manifest rejected: " + mErr);
                        } else {
                            // The .reach sidecar (the observed-cell
                            // bookkeeping; the path derives from the bound
                            // manifest's uuid).
                            const std::string reachVfs =
                                manifestVfs.substr(0, manifestVfs.size() - 13) + "reach";
                            const std::vector<uint8_t> reachBytes =
                                ReadLooseBakeFile(args.contentDir, reachVfs);
                            tour::CaptureReachFile reach;
                            if (reachBytes.empty() || !tour::ParseCaptureReach(reachBytes.data(),
                                                                               reachBytes.size(),
                                                                               reach)) {
                                gateRefuse("the capture set '" + manifestVfs + "'",
                                           "the .reach sidecar is missing or "
                                           "unreadable");
                            } else {
                                auto rowCells = [&](uint32_t row) {
                                    for (const auto& e : reach.entries)
                                        if (e.rowIndex == row)
                                            return &e.cells;
                                    return static_cast<const std::vector<tour::CellId>*>(nullptr);
                                };
                                tour::CubemapBakeConfigHashInputs cfgHash =
                                    tour::CanonicalCubemapCfgHash(esNode);
                                const auto faces =
                                    ReadLooseBakeFile(args.contentDir, manifestVfs + ".radiance");
                                if (!faces.empty())
                                    cfgHash.radianceHash =
                                        tour::BakeInputHash(faces.data(), faces.size());
                                // The set-level fast path: the recorded fold
                                // matches → every row is fresh.
                                std::string folded = cfgHash.radianceHash;
                                for (const auto& row : rows)
                                    row.AppendToBakeFold(folded);
                                const bool setFresh =
                                    !sn.giCapturesHash.empty() &&
                                    tour::BakeInputHash(folded) == sn.giCapturesHash;
                                if (!setFresh) {
                                    // Match the cooker's whole-scene fold for GPU-rendered faces.
                                    tour::BakeCellGrid renderedGrid;
                                    if (!faces.empty())
                                        renderedGrid = tour::BuildBakeCellGrid(
                                            *gateCluster, tour::BakeCellScope::WholeScene);
                                    const auto& captureGrid =
                                        faces.empty() ? ensureGrid() : renderedGrid;
                                    for (size_t r = 0; r < rows.size(); ++r) {
                                        const auto& row = rows[r];
                                        if (row.inputHash.empty()) {
                                            gateRefuse("the capture '" + row.vfsPath + "'",
                                                       "the row carries NO "
                                                       "bake-input hash (a "
                                                       "pre-invalidation bake)");
                                            continue;
                                        }
                                        const auto* cells = rowCells(uint32_t(r));
                                        cfgHash.nightCapture = row.hasNight;
                                        cfgHash.solarCapture = row.solar;
                                        cfgHash.diffuseSH = !row.diffuse.empty();
                                        cfgHash.diffuseOnly = row.diffuseOnly;
                                        const std::string fresh = tour::CubemapBakeUnitHash(
                                            captureGrid,
                                            *gateCluster,
                                            row.position,
                                            row.influenceRadius,
                                            row.fadeRadius,
                                            row.boxMin,
                                            row.boxMax,
                                            row.pinned,
                                            cfgHash,
                                            cells ? *cells : std::vector<tour::CellId>{});
                                        if (fresh != row.inputHash) {
                                            // The same shape as the volume
                                            // refusal: recorded vs fresh plus
                                            // the gate's component hashes, so
                                            // the diverging fold names itself
                                            // from the log alone.
                                            const std::string detail =
                                                "the scene changed since the "
                                                "bake (env/lights/geometry "
                                                "or the capture config)"
                                                "; recorded=" +
                                                row.inputHash + " fresh=" + fresh + "; gate " +
                                                diagParts(*gateCluster, captureGrid);
                                            gateRefuse("the capture '" + row.vfsPath + "'", detail);
                                        }
                                    }
                                }
                                if (!gateFailed) {
                                    embedGi(manifestVfs, "capture-set manifest");
                                    embedGi(reachVfs, "capture-reach sidecar");
                                    for (const auto& row : rows) {
                                        if (row.diffuseOnly)
                                            continue;
                                        for (uint8_t key = 0; key < row.KeyCount(); ++key)
                                            if (!embedGi(row.KeyPath(key), "cubemap capture")) {
                                                gateRefuse(
                                                    "the capture '" + row.vfsPath + "'",
                                                    "a required cubemap endpoint is missing");
                                                return 1;
                                            }
                                    }
                                    for (auto& sc : ownedPages)
                                        sc->RegisterGiBinding(tour::GiBinding::Kind::Cubemap,
                                                              manifestVfs);
                                    tool::out()
                                        << "Registered + embedded capture set '" << manifestVfs
                                        << "' (" << rows.size() << " captures, gate-verified"
                                        << (setFresh ? " via the set fold" : " per-row") << ")\n";
                                }
                            }
                        }
                    }
                }
            }
            if (gateFailed)
                return 1;
        }
        // ---- The REGULAR-volume manifest (a different bake family,
        // not scene-bound yet): the legacy stem discovery stays ----
        if (!independent) {
            const std::vector<std::string> stems = BakeStems(args);
            auto findStemWith = [&](const char* suffix) {
                for (const std::string& stem : stems) {
                    const std::string vfs = "gi/" + stem + "." + suffix;
                    if (!ReadLooseBakeFile(args.contentDir, vfs).empty())
                        return stem;
                }
                return std::string();
            };
            const std::string stem = findStemWith("regmanifest");
            if (!stem.empty()) {
                const std::string manifestVfs = "gi/" + stem + ".regmanifest";
                std::vector<uint8_t> manifest = ReadLooseBakeFile(args.contentDir, manifestVfs);
                if (manifest.empty()) {
                    tool::err() << "volume manifest '" << manifestVfs
                                << "' unreadable — binding kept, not embedded\n";
                } else {
                    giBlobs.emplace_back(manifestVfs, std::move(manifest));
                    std::vector<std::string> rowList;
                    std::string cur;
                    for (char c : giBlobs.back().second) {
                        if (c == '\n' || c == '\r') {
                            const std::string p = smvk::bake::SplitManifestRow(cur);
                            if (!p.empty())
                                rowList.push_back(p);
                            cur.clear();
                        } else
                            cur.push_back(c);
                    }
                    const std::string p = smvk::bake::SplitManifestRow(cur);
                    if (!p.empty())
                        rowList.push_back(p);
                    for (const std::string& row : rowList) {
                        std::vector<uint8_t> bytes = ReadLooseBakeFile(args.contentDir, row);
                        if (bytes.empty()) {
                            tool::err()
                                << "volume bake file '" << row << "' unreadable — not embedded\n";
                            continue;
                        }
                        giBlobs.emplace_back(row, std::move(bytes));
                    }
                }
                for (auto& sc : scenePages)
                    sc->RegisterGiBinding(tour::GiBinding::Kind::RegManifest, stem);
                tool::out() << "Registered regmanifest GI '" << stem << "'\n";
            }
        }
    } else {
        tool::out() << "ignoreVfs: loose bake-file resolution skipped - "
                       "the pak carries the scene's own content only (no gi/ "
                       "bake payloads, no bindings)\n";
    }

    // ::tour::World sun per scene (::tour::App parity: first directional wins as the
    // runtime sun). Authored directionals always survive; sunless scenes
    // synthesize one from the ENV BLOCK (EnvForBake — one authored sun).
    size_t synthesizedSuns = 0;
    for (auto& sc : scenePages)
        synthesizedSuns += EnsureWorldSun(*sc, EnvForBake(*sc, args)) ? 1u : 0u;
    if (synthesizedSuns)
        tool::out() << "::tour::World sun synthesized (env block) for " << synthesizedSuns
                    << " page(s)\n";

    // Sun of record -> the scene's look env (sun fields only): an
    // AUTHORED directional (imported KHR punctual or tour-created) is
    // scene CONTENT — it wins over the env block's sun fields so exactly
    // ONE sun reaches the ::tour::App (the env keeps its sky/fog/exposure). The
    // env block is lux-native, so the light's lux copies straight in (no
    // conversion). A synthesized WorldSun already carries the env's own
    // values — the seed is a no-op there (float-exact round trip).
    for (auto& sc : scenePages) {
        if (!sc->m_hierarchy.envAuthored)
            continue; // runtime seeds from the light at load
        const ::tour::TransformHierarchy& scene = sc->m_hierarchy;
        glm::vec3 toSun(0.0f);
        glm::vec3 sunColor(0.0f);
        float sunLux = 0.0f;
        bool hasSun = false;
        // Deterministic node order (the table's row storage order is
        // not); the aim axis after the coordFix basis change (the same
        // plain read as ResolveSceneLights / ::tour::CollectStaticBakeLights).
        std::vector<uint32_t> nodes;
        nodes.reserve(scene.tables.lights.size());
        for (const ::tour::LightRow& row : scene.tables.lights)
            nodes.push_back(row.node);
        std::sort(nodes.begin(), nodes.end());
        const glm::vec3 aimAxis = GltfPunctualAimAxis(0);
        for (uint32_t node : nodes) {
            if (node >= scene.globalTransform.size())
                continue;
            const ::tour::LightRow* lit = FindLight(scene, node);
            if (!lit)
                continue;
            const tour::WorldPageLightHandle handle = sc->lights.getHandle(lit->light);
            if (!handle.valid())
                continue;
            const ::tour::SceneLight* L = sc->lights.get(handle);
            if (!L || L->type != ::tour::SceneLight::Type::Directional)
                continue;
            // The synthesized WorldSun mirrors the env block's sun
            // (EnsureWorldSun seeds it FROM EnvForBake), and the
            // asin/atan2 reconstruction below is NOT a bit-exact inverse
            // of that sin/cos seed: "resolving" it perturbed the authored
            // env's az/el in the last bits, which is exactly what made the
            // cook's bake-input ENV hash diverge from this gate's (and
            // refused every freshly baked capture). The seed is a literal
            // no-op - skip it, keep the authored env bits intact.
            if (sc->GetLightUri(handle) == "sun/world")
                continue;
            glm::vec3 emis = glm::vec3(scene.globalTransform[node] * glm::vec4(aimAxis, 0.0f));
            if (glm::length(emis) < 1e-6f)
                continue;
            toSun = -glm::normalize(emis);
            sunColor = L->color;
            sunLux = L->intensity;
            hasSun = true;
            break; // single-sun renderer: first directional wins
        }
        if (!hasSun)
            continue;
        tour::SceneEnv& e = sc->m_hierarchy.environment;
        e.sunElevation = glm::degrees(std::asin(glm::clamp(toSun.y, -1.0f, 1.0f)));
        e.sunAzimuth = glm::degrees(std::atan2(toSun.x, toSun.z));
        if (e.sunAzimuth < 0.0f)
            e.sunAzimuth += 360.0f;
        e.sunColor = sunColor;
        e.sunIntensity = sunLux; // lux-native env: straight in
        tool::out() << "Env sun resolved from the sun light: az=" << e.sunAzimuth
                    << " el=" << e.sunElevation << " I=" << e.sunIntensity << " (lux)\n";
    }

    // GI blobs embedded into the pak (discovery only — pak bakes
    // nothing; cook + GiBaker own every bake): the discovered GiBaker
    // bake files (probe octree, regular/convex manifests + rows) and the
    // lightmap .sglm. Every entry is (vfsPath, bytes) — Texture blobs
    // at gi/... paths embedded after Serialize below (::tour::PakBackend serves
    // by path).

    // ---------------------------------------------------------------------------
    // Preconvolved specular cubemaps: the COOK baked + wrote them loose
    // (gi/cubemaps/<base>[_N].ktx2 + the .cubemanifest, via
    // CubemapVfsPath/CubemapManifestVfsPath — the ID-keyed capture-set
    // paths under the canonical gi/ bake-asset home); the loose
    // discovery below embeds them as Texture blobs after SerializeClusters
    // (::tour::PakBackend serves by path). Pak never captures — bake flags are
    // rejected above (run cook.exe).
    // ---------------------------------------------------------------------------
    std::vector<std::pair<std::string, std::vector<uint8_t>>> cubemapKtx;
    // ---------------------------------------------------------------------------

    // Probe names (--giProbes), registered on every cooked cluster (the
    // serializer unions them into one pak-level Gi registry). Names are
    // the STABLE bake stems now (GiBaker writes gi/<stem>.sggi directly):
    // the runtime resolves gi/<name>.sggi by path, pak or loose.
    for (const std::string& probe : args.giProbes) {
        for (auto& sc : scenePages)
            sc->RegisterGiBinding(tour::GiBinding::Kind::Probe, probe);
        tool::out() << "Registered probe GI '" << probe << "'\n";
    }

    const auto serializeStageStart = std::chrono::steady_clock::now();
    // Declared BEFORE the writer so it is destroyed AFTER it: the streaming
    // writer opens the output file eagerly, so a failure on any path below
    // leaves a half-written pak. This guard removes it unless the cook commits
    // (the corrupt-source tests assert a failed cook writes NOTHING) — and it
    // must run only after the writer has closed the file handle.
    struct OutPakCleanup {
        std::string path;
        bool committed = false;
        ~OutPakCleanup() {
            if (committed || path.empty())
                return;
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } outPakCleanup{args.outPak};
    tour::PakWriter writer;
    writer.SetCompression(args.compress ? smvk::PakCompression::Lz4 : smvk::PakCompression::None,
                          args.lz4Accel);
    // Stream the pak straight to disk (blobs flush at 512 MB) instead of
    // building one multi-GB image in memory. Byte-identical to the old
    // Finalize() path, minus the O(pak) peak memory.
    {
        std::error_code bec;
        std::filesystem::create_directories(std::filesystem::path(args.outPak).parent_path(), bec);
    }
    std::string beginErr;
    // The project's node schemas (--schema files, parsed here into the
    // cooked registry the serializer emits as the "#schemas" blob).
    std::vector<smvk::NodeSchema> cookSchemas;
    for (const std::string& file : args.schemaFiles) {
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            tool::err() << "cannot open --schema file: " << file << std::endl;
            return 1;
        }
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        std::vector<smvk::NodeSchema> parsed;
        std::string serr;
        if (!smvk::ParseNodeSchemaFile(text, parsed, serr)) {
            tool::err() << "--schema file '" << file << "' failed: " << serr << std::endl;
            return 1;
        }
        for (smvk::NodeSchema& s : parsed)
            cookSchemas.push_back(std::move(s));
    }
    // setSchema authors a contiguous float prefix and optional terminal text.
    // Reject mismatched layouts before opening the destination pak.
    for (const auto& tour : definitions) {
        for (const auto& command : tour.commands) {
            if (command.verb != ::tour::Verb::SetSchema)
                continue;
            const auto schema =
                std::find_if(cookSchemas.begin(), cookSchemas.end(), [&](const auto& s) {
                    return std::to_string(s.id) == command.text;
                });
            if (schema == cookSchemas.end()) {
                tool::err() << "setSchema " << command.text << " needs a matching --schema file\n";
                return 1;
            }
            size_t bytes = 0;
            bool stringTail = false;
            for (const auto& field : schema->fields) {
                using Type = smvk::SchemaFieldType;
                if (stringTail || (field.type != Type::F32 && field.type != Type::Vec2 &&
                                   field.type != Type::Vec3 && field.type != Type::Vec4 &&
                                   field.type != Type::Str)) {
                    tool::err() << "unsupported setSchema field " << field.name << "\n";
                    return 1;
                }
                stringTail = field.type == Type::Str;
                if (!stringTail)
                    bytes += size_t(field.stride) * field.count;
            }
            if (stringTail != command.flag ||
                bytes != command.schemaFields.size() * sizeof(float)) {
                tool::err() << "setSchema layout mismatch for " << schema->name << "\n";
                return 1;
            }
        }
    }
    if (!writer.BeginFile(args.outPak, &beginErr)) {
        tool::err() << "Cannot open output: " << beginErr << std::endl;
        return 1;
    }
    if (independent && !writer.AddBlob(tour::PakAssetKind::IndependentWorlds,
                                       tour::kIndependentWorldsPath,
                                       std::vector<uint8_t>{1})) {
        tool::err() << "Cannot mark independent worlds\n";
        return 1;
    }
    for (auto& [stem, paths] : worldBakePaths) {
        if (!writer.AddBlob(
                tour::PakAssetKind::Plan, tour::GiRegistryPath(stem), std::move(paths))) {
            tool::err() << "Cannot write bake ownership for " << stem << "\n";
            return 1;
        }
    }
    smvk::WorldPageSerializeStats stats;

    std::string err;
    std::vector<const tour::WorldPage*> cookPtrs;
    for (auto& sc : scenePages)
        cookPtrs.push_back(sc.get());
    // The sound-id map as PARALLEL arrays (the SerializeClusters raw-
    // pointer convention — a pair array's stride would break the walk).
    std::vector<std::string> soundIdPaths;
    std::vector<uint64_t> soundIdVals;
    soundIdPaths.reserve(args.soundIds.size());
    soundIdVals.reserve(args.soundIds.size());
    for (const auto& [p, id] : args.soundIds) {
        soundIdPaths.push_back(p);
        soundIdVals.push_back(id);
    }
    if (cookPtrs.empty()) {
        // Terrain-only / ASSET-ONLY pak (no clusters): valid — the
        // terrain blobs and/or the content-set Texture blobs carry it.
        // Anything else was rejected at ParseArgs (artifacts/tour/
        // content-set all empty never reaches here).
        if (args.terrainDir.empty() && args.contentSet.empty() && args.shaderDir.empty()) {
            tool::err() << "Serialize failed: no clusters to serialize" << std::endl;
            return 1;
        }
    } else if (!SerializeClusters(cookPtrs,
                                  sceneNames,
                                  writer,
                                  &stats,
                                  &err,
                                  args.excludeVfsPaths.empty() ? nullptr
                                                               : args.excludeVfsPaths.data(),
                                  args.excludeVfsPaths.size(),
                                  soundIdPaths.empty() ? nullptr : soundIdPaths.data(),
                                  soundIdVals.empty() ? nullptr : soundIdVals.data(),
                                  soundIdVals.size(),
                                  cookSchemas.empty() ? nullptr : cookSchemas.data(),
                                  cookSchemas.size())) {
        tool::err() << "Serialize failed: " << err << std::endl;
        return 1;
    }
    // Static authored environment volumes are COOKED, not rasterized at
    // runtime. Each scene publishes immutable OBB/appearance metadata once
    // and individually seekable 64m candidate pages keyed by a stable
    // scene namespace. Editor/loose sources still use the rebuild path.
    for (size_t i = 0; i < scenePages.size(); ++i) {
        const auto& scene = scenePages[i]->m_hierarchy;
        if (scene.tables.envs.empty())
            continue; // no authored zone geometry: ordinary base env
        const auto extent = tour::worldpartition::ComputeEnvGridExtent(
            scene, tour::worldpartition::EnvGridBounds{glm::vec3(0), glm::vec3(0)});
        tour::worldpartition::WorldEnvTiles baked;
        if (!baked.Build(
                scene, extent.gridMin, extent.dimX, extent.dimZ, extent.yMin, extent.yMax) ||
            !tour::AddEnvTiles(writer, tour::SceneWorldId(sceneNames[i]), baked)) {
            tool::err() << "Environment page cook failed for scene '" << sceneNames[i] << "'"
                        << std::endl;
            return 1;
        }
        tool::out() << "Cooked exact environment candidate pages for scene '" << sceneNames[i]
                    << "' (" << baked.DimX() << "x" << baked.DimZ() << " subcells, "
                    << baked.RecordCount() << " immutable looks/shapes)\n";
    }

    // Optional Map placement pages share this pak with local Scene assets.
    // Each page remains addressable by durable (WorldId, WorldCellKey).
    if (!args.mapFile.empty()) {
        std::ifstream file(args.mapFile, std::ios::binary);
        if (!file) {
            tool::err() << "Cannot open map: " << args.mapFile << std::endl;
            return 1;
        }
        const std::string source((std::istreambuf_iterator<char>(file)),
                                 std::istreambuf_iterator<char>());
        tour::Map map;
        std::string mapError;
        tour::CompiledMapTiles compiled;
        if (!tour::ParseMap(source, map, mapError) ||
            !tour::CompileMapTilePlacements(map, compiled) ||
            !tour::AddMapTiles(writer, compiled)) {
            tool::err() << "Map tile cook failed: " << mapError << std::endl;
            return 1;
        }
    }
    // Legacy tours use the original singleton. Named worlds own separate sidecars.
    for (size_t wi = 0; wi < definitions.size(); ++wi) {
        const auto& tour = definitions[wi];
        if (tour.shapePlacements.empty())
            continue;
        // A placement must resolve to actual packed source content.
        // The recipe owns it here or through a declared dependency;
        // never ship a dangling logical path that fails at load.
        for (const auto& placement : tour.shapePlacements) {
            if (!placement.enabled)
                continue;
            const bool local =
                std::find(args.contentSet.begin(), args.contentSet.end(), placement.source) !=
                args.contentSet.end();
            const bool shared = std::find(args.excludeVfsPaths.begin(),
                                          args.excludeVfsPaths.end(),
                                          placement.source) != args.excludeVfsPaths.end();
            if (!local && !shared) {
                tool::err() << "shapeInstance '" << placement.name
                            << "' references an unclaimed .shape asset: " << placement.source
                            << " (include in recipe or declared dependency)" << std::endl;
                return 1;
            }
            auto shapeBytes = vfs.TryRead(placement.source);
            tour::ShapeAsset parsedShape;
            std::string shapeErr;
            if (!shapeBytes ||
                !tour::ParseShapeAsset(
                    std::string(shapeBytes->begin(), shapeBytes->end()), parsedShape, shapeErr)) {
                tool::err() << "shapeInstance '" << placement.name
                            << "' failed to resolve .shape: " << placement.source << " ("
                            << shapeErr << ")" << std::endl;
                return 1;
            }
            if (parsedShape.kind != tour::ShapeKind::Spline &&
                parsedShape.kind != tour::ShapeKind::PointCloud) {
                tool::err() << "shapeInstance '" << placement.name
                            << "' requires spline or point_cloud .shape "
                            << "(triangle primitives use OBJ/mesh): " << placement.source
                            << std::endl;
                return 1;
            }
        }
        if (!independent && sceneNames.size() != 1) {
            tool::err() << "Shape placements require exactly one cooked"
                           " scene per pak (multi-scene placement ownership needs"
                           " scene-keyed sidecars)"
                        << std::endl;
            return 1;
        }
        const std::string source = tour::SerializeShapePlacements(tour);
        if (!writer.AddBlob(tour::PakAssetKind::ShapePlacements,
                            independent ? tour::ScenePlacementPath(sceneNames[wi])
                                        : std::string(tour::kShapePlacementsPakPath),
                            std::vector<uint8_t>(source.begin(), source.end()))) {
            tool::err() << "Shape placement AddBlob failed" << std::endl;
            return 1;
        }
    }
    if (!args.excludeVfsPaths.empty())
        tool::out() << "Cross-pak texture excludes: " << args.excludeVfsPaths.size()
                    << " path(s) not embedded"
                    << " (dependency-owned; resolved through the mounted paks)" << std::endl;
    // Preconvolved cubemaps ride as Texture blobs under their VFS paths
    // (::tour::PakBackend serves them; CubemapLibrary::Load resolves them). Added
    // after the cluster serialize so the cook stages above never see
    // synthetic textures in the asset pool. The .cubemanifest (if any) is
    // text inside a Texture payload — served by path, decoded by the
    // cubemap manifest parser, never as an image.
    const std::set<std::string> excludedPaths(args.excludeVfsPaths.begin(),
                                              args.excludeVfsPaths.end());
    for (auto& [vfsPath, ktx] : cubemapKtx) {
        if (excludedPaths.contains(vfsPath))
            continue;
        std::vector<uint8_t> payload =
            tour::BuildTexturePayload(vfsPath, -1, -1, -1, -1, std::span<const uint8_t>(ktx));
        if (!writer.AddBlob(tour::PakAssetKind::Texture, vfsPath, std::move(payload))) {
            tool::err() << "Cubemap AddBlob failed: " << vfsPath << std::endl;
            return 1;
        }
        const bool isManifest =
            vfsPath.size() >= 13 && vfsPath.compare(vfsPath.size() - 13, 13, ".cubemanifest") == 0;
        tool::out() << (isManifest ? "Embedded cubemap manifest " : "Embedded cubemap ") << vfsPath
                    << " (" << ktx.size() << " B" << (isManifest ? " text" : " ktx2") << ")\n";
    }
    // GI payloads embedded into the pak (the discovered GiBaker
    // bake files + the lightmap .sglm — pak bakes nothing): Texture
    // blobs at their gi/... paths — ::tour::PakBackend serves by path, so the
    // runtime's binding-first loaders read everything straight out of
    // this pak (no loose bake files needed; loose files still override
    // through the overlay by the same paths). Same path-embed pattern
    // as the .cubemanifest text above.
    for (auto& [vfsPath, bytes] : giBlobs) {
        if (excludedPaths.contains(vfsPath))
            continue;
        std::vector<uint8_t> payload =
            tour::BuildTexturePayload(vfsPath, -1, -1, -1, -1, std::span<const uint8_t>(bytes));
        if (!writer.AddBlob(tour::PakAssetKind::Texture, vfsPath, std::move(payload))) {
            tool::err() << "GI AddBlob failed: " << vfsPath << std::endl;
            return 1;
        }
        tool::out() << "Embedded GI " << vfsPath << " (" << bytes.size() << " B)\n";
    }
    // Anim clips are their own VFS-addressable kind. Store the authored
    // tourAnim text directly; no texture envelope or KTX interpretation.
    for (auto& [vfsPath, bytes] : animBlobs) {
        const size_t size = bytes.size();
        if (!writer.AddBlob(tour::PakAssetKind::Anim, vfsPath, std::move(bytes))) {
            tool::err() << "Anim AddBlob failed: " << vfsPath << std::endl;
            return 1;
        }
        tool::out() << "Embedded anim clip " << vfsPath << " (" << size << " B text)\n";
    }
    // Baked placement cooked blobs: the PointInstancer cloud's resolved
    // physical ranges + bounds + bucketed tiles, as their own kind (read via
    // ::tour::PakReader::Find by path — not VFS, not a content-id asset).
    for (auto& [vfsPath, bytes] : bakedPlacementBlobs) {
        const size_t size = bytes.size();
        if (!writer.AddBlob(tour::PakAssetKind::BakedPlacement, vfsPath, std::move(bytes))) {
            tool::err() << "Baked placement AddBlob failed: " << vfsPath << std::endl;
            return 1;
        }
        tool::out() << "Embedded baked placement " << vfsPath << " (" << size << " B)\n";
    }
    // ---- SHADER blobs (the engine-shaders.pak mode) ---------------------
    // (See PackShaderTree/PackShaderList — the shared validated embeds,
    // used by the standalone shader-pack branch in Run too.)
    if (!args.shaderDir.empty() && !PackShaderTree(args.shaderDir, writer))
        return 1;
    if (!args.shaderList.empty() && !PackShaderList(args.shaderList, writer))
        return 1;
    // A recipe can explicitly own a material texture or bake that the
    // scene serializer already wrote. Preserve that representation (and
    // its color-space policy). Unreferenced claims still need a payload.
    std::set<std::string> embeddedTextures;
    for (const auto& entry : writer.Entries())
        if (entry.kind == tour::PakAssetKind::Texture)
            embeddedTextures.insert(entry.path);
    bool settingsPacked = false;
    std::set<std::string> explicitSounds;
    for (const std::string& vfsPath : args.contentSet) {
        if (embeddedTextures.contains(smvk::vfs::Normalize(vfsPath)))
            continue;
        if (!vfs.Exists(vfsPath)) {
            tool::err() << "Content-set path not found through the VFS: " << vfsPath << std::endl;
            return 1;
        }
        auto bytes = vfs.TryRead(vfsPath);
        if (!bytes || bytes->empty()) {
            tool::err() << "Content-set path unreadable: " << vfsPath << std::endl;
            return 1;
        }
        // Settings are package metadata. Only this exact filename opts in.
        if (std::filesystem::path(vfsPath).filename() == tour::kPakSettingsPath) {
            if (settingsPacked) {
                tool::err() << "Multiple settings.ini files in one pak: " << vfsPath << std::endl;
                return 1;
            }
            try {
                (void)tour::SettingsRegistry::ParseBytes(*bytes);
            } catch (const std::exception& e) {
                tool::err() << "Invalid " << vfsPath << ": " << e.what() << std::endl;
                return 1;
            }
            if (!writer.AddBlob(
                    tour::PakAssetKind::Settings, tour::kPakSettingsPath, std::move(*bytes))) {
                tool::err() << "Cannot pack " << vfsPath << std::endl;
                return 1;
            }
            settingsPacked = true;
            continue;
        }
        std::string ext = vfsPath.substr(vfsPath.rfind('.'));
        for (char& ch : ext)
            ch = char(std::tolower(static_cast<unsigned char>(ch)));
        if (ext == ".wav") {
            // A SOUND asset: raw .wav bytes as a Sound-kind blob (the
            // second VFS-addressable kind - ::tour::PakBackend serves it by
            // path, the runtime decodes via LoadWavFromMemory). Never
            // transcoded.
            const size_t wavBytes = bytes->size();
            explicitSounds.insert(smvk::vfs::Normalize(vfsPath));
            if (!writer.AddBlob(tour::PakAssetKind::Sound, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            tool::out() << "Embedded content-set sound " << vfsPath << " (" << wavBytes
                        << " B wav)\n";
            continue;
        }
        if (ext == ".spv") {
            // A PROJECT-AUTHORED SHADER asset: the compiled bytecode
            // VERBATIM as a Shader-kind blob (the third VFS-addressable
            // kind - the shader library validates + serves it by path).
            // The SPIR-V magic is validated here - a corrupt blob
            // never ships (the runtime's read gate is the second one).
            if (tour::DetectBytecode(bytes->data(), bytes->size()) != tour::Bytecode::Spirv) {
                tool::err() << "Content-set shader failed SPIR-V"
                               " validation (truncated or wrong backend?): "
                            << vfsPath << std::endl;
                return 1;
            }
            const size_t spvBytes = bytes->size();
            if (!writer.AddBlob(tour::PakAssetKind::Shader, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            tool::out() << "Embedded content-set shader " << vfsPath << " (" << spvBytes
                        << " B spv)\n";
            continue;
        }
        if (ext == ".shape") {
            // First-class .shape content: validate source before storing
            // verbatim, so corrupt assets never reach packaged games.
            tour::ShapeAsset shape;
            std::string reason;
            if (!tour::ParseShapeAsset(std::string(bytes->begin(), bytes->end()), shape, reason)) {
                tool::err() << "Content-set shape invalid: " << reason << " (" << vfsPath << ")"
                            << std::endl;
                return 1;
            }
            if (!writer.AddBlob(tour::PakAssetKind::Shape, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set shape AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            continue;
        }
        if (ext == ".tourfx") {
            std::string reason;
            std::vector<uint8_t> cooked;
            const std::string text(bytes->begin(), bytes->end());
            if (!tour::motion::cookEffect(vfsPath, text, cooked, reason)) {
                tool::err() << "Particle effect invalid: " << reason << std::endl;
                return 1;
            }
            if (!writer.AddBlob(tour::PakAssetKind::ParticleEffect, vfsPath, std::move(cooked))) {
                tool::err() << "Particle effect AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            continue;
        }
        if (ext == ".statemachine" || ext == ".navmesh") {
            std::string reason;
            const std::string text(bytes->begin(), bytes->end());
            if (ext == ".statemachine") {
                tour::StateMachineAsset graph;
                if (!tour::ParseStateMachineText(text, graph, reason)) {
                    tool::err() << "Content-set statemachine invalid: " << reason << " (" << vfsPath
                                << ")" << std::endl;
                    return 1;
                }
            } else {
                tour::NavMeshAsset nav;
                if (!tour::ParseNavMeshText(text, nav, reason)) {
                    tool::err() << "Content-set navmesh invalid: " << reason << " (" << vfsPath
                                << ")" << std::endl;
                    return 1;
                }
            }
            const auto kind = ext == ".statemachine" ? tour::PakAssetKind::StateMachine
                                                     : tour::PakAssetKind::NavMesh;
            if (!writer.AddBlob(kind, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set gameplay graph/navmesh AddBlob failed: " << vfsPath
                            << std::endl;
                return 1;
            }
            continue;
        }
        if (ext == ".spriteset") {
            tour::SpriteSet sheet;
            std::string reason;
            if (!tour::ParseSpriteSetText(
                    std::string(bytes->begin(), bytes->end()), sheet, reason)) {
                tool::err() << "Content-set spriteset invalid: " << reason << ": " << vfsPath
                            << std::endl;
                return 1;
            }
            if (!vfs.Exists(sheet.texture)) {
                tool::err() << "Content-set spriteset texture missing: " << sheet.texture
                            << std::endl;
                return 1;
            }
            if (!writer.AddBlob(tour::PakAssetKind::SpriteSet, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            continue;
        }
        if (ext == ".audiograph") {
            // An AUTHORED AUDIO GRAPH: the authored text VERBATIM as an
            // AudioGraph-kind blob (the fourth VFS-addressable kind -
            // served by path, parsed by the runtime after ReadAsset).
            // The STRICT parser validates it here - a malformed graph
            // never ships (the corrupt-refused discipline, same as the
            // shader magic gate above; the catalog's ids pass is the
            // first gate).
            tour::AudioGraphDoc doc;
            std::string perr, pwarn;
            std::vector<std::string> pwarnings;
            std::string text(bytes->begin(), bytes->end());
            if (!tour::ParseAudioGraphText(text, doc, perr, &pwarnings)) {
                tool::err() << "Content-set audiograph failed to parse (" << perr
                            << "): " << vfsPath << std::endl;
                return 1;
            }
            const size_t agBytes = bytes->size();
            if (!writer.AddBlob(tour::PakAssetKind::AudioGraph, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            tool::out() << "Embedded content-set audiograph " << vfsPath << " (" << agBytes
                        << " B, " << doc.cues.size() << " cues)\n";
            continue;
        }
        if (ext == ".skybox") {
            // An AUTHORED PROCEDURAL SKYBOX (.skybox — the reusable sky
            // asset, Engine/Scene/skybox_asset.h): the authored JSON
            // verbatim as a Skybox-kind blob (VFS-addressable, parsed by
            // the runtime after ReadAsset). The strict reader validates it
            // here - a malformed skybox never ships.
            try {
                (void)tour::ReadSkyboxAsset(
                    nlohmann::json::parse(std::string(bytes->begin(), bytes->end())));
            } catch (const std::exception& ex) {
                tool::err() << "Content-set skybox failed to parse (" << ex.what()
                            << "): " << vfsPath << std::endl;
                return 1;
            }
            if (!writer.AddBlob(tour::PakAssetKind::Skybox, vfsPath, std::move(*bytes))) {
                tool::err() << "Content-set skybox AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            tool::out() << "Embedded content-set skybox " << vfsPath << "\n";
            continue;
        }
        std::vector<uint8_t> embed;
        // Artistic grading LUTs are a typed view of catalog textures
        // under luts/. Preserve their PNG-encoded 32^3 strip so the
        // runtime LUT decoder can read the original pixels; ordinary
        // textures retain the KTX2 conversion. No runtime file scan.
        const size_t lutPart = vfsPath.find("luts/");
        const bool isLut =
            lutPart != std::string::npos && (lutPart == 0 || vfsPath[lutPart - 1] == '/');
        if (isLut) {
            static constexpr uint8_t pngSignature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
            if (ext != ".png" || bytes->size() < sizeof(pngSignature) ||
                !std::equal(std::begin(pngSignature), std::end(pngSignature), bytes->begin())) {
                tool::err() << "LUT must be a PNG strip in luts/: " << vfsPath << std::endl;
                return 1;
            }
            embed = std::move(*bytes);
        } else if (ext == ".ktx2" || ext == ".cubemanifest" || ext == ".givolumemanifest" ||
                   ext == ".givolume") {
            embed = std::move(*bytes);
        } else if (ext == ".sdf" || ext == ".geometry" || ext == ".cooked" || ext == ".meta") {
            // Cook-derived sidecars (mesh-local .geometry.sdf volume, cooked
            // geometry, cook marker, identity ledger) are not content-set
            // textures — skip them instead of trying to decode as an image.
            continue;
        } else {
            // A source image: transcode to KTX2 (RGBA8, sRGB — the
            // authored-color assumption; data textures ship as .ktx2).
            std::string terr;
            if (!TranscodeImageToKtx2(bytes->data(), bytes->size(), true, vfsPath, embed, terr)) {
                tool::err() << "Content-set transcode failed: " << vfsPath << " (" << terr << ")"
                            << std::endl;
                return 1;
            }
        }
        std::vector<uint8_t> payload =
            tour::BuildTexturePayload(vfsPath, -1, -1, -1, -1, std::span<const uint8_t>(embed));
        if (!writer.AddBlob(tour::PakAssetKind::Texture, vfsPath, std::move(payload))) {
            tool::err() << "Content-set AddBlob failed: " << vfsPath << std::endl;
            return 1;
        }
        tool::out() << "Embedded content-set " << vfsPath << " (" << embed.size() << " B ktx2)\n";
    }
    // ---- scene-referenced sounds (the emitter association's clips) ----
    // Every sound the cooked scenes' audio sources reference embeds as
    // a Sound-kind blob at its VFS path - UNLESS a dependency pak owns
    // it (excludeVfsPaths, the same ownership exclude as textures): the
    // scene's ids still stamp, the runtime resolves the bytes through
    // the mounted backends. The scene blob's audio section already
    // FAILED (or warned) on unresolved ids above.
    {
        std::vector<std::string> soundPaths;
        for (const auto& sc : scenePages)
            for (const ::tour::AudioSourceRow& row : sc->m_hierarchy.tables.audioSources)
                for (const ::tour::AudioSoundRef& s : row.source.sounds)
                    if (!s.assetPath.empty())
                        soundPaths.push_back(s.assetPath);
        std::sort(soundPaths.begin(), soundPaths.end());
        soundPaths.erase(std::unique(soundPaths.begin(), soundPaths.end()), soundPaths.end());
        for (const std::string& vfsPath : soundPaths) {
            if (excludedPaths.contains(vfsPath) ||
                explicitSounds.contains(smvk::vfs::Normalize(vfsPath)))
                continue;
            auto bytes = vfs.TryRead(vfsPath);
            if (!bytes || bytes->empty()) {
                tool::err() << "Sound not found through the VFS: " << vfsPath << std::endl;
                return 1;
            }
            const size_t wavBytes = bytes->size();
            if (!writer.AddBlob(tour::PakAssetKind::Sound, vfsPath, std::move(*bytes))) {
                tool::err() << "Sound AddBlob failed: " << vfsPath << std::endl;
                return 1;
            }
            tool::out() << "Embedded sound " << vfsPath << " (" << wavBytes << " B wav)\n";
        }
    }
    // Tiled terrain (optional, independent of clusters): terrain.meta +
    // H/S PNGs -> Terrain blobs. Runs for mixed and terrain-only paks;
    // empty scenePages serialize to zero scene blobs (valid: the
    // runtime loads terrain straight from the Terrain blobs).
    if (!args.terrainDir.empty()) {
        std::string terrErr;
        if (!terraincook::CookTerrainBlobs(args.terrainDir, writer, terrErr, cookPtrs)) {
            tool::err() << "Terrain cook failed: " << terrErr << std::endl;
            return 1;
        }
    }
    // ---- LEVEL blob (the exploration spike; see Engine/Asset/level.h) ----
    // ONE composite levels/<name>.level blob packing the playable unit:
    // the scene payload + the baked data this pak carries (the cubemap
    // set manifest + KTX2 rows from cubemapKtx + the GI payloads from
    // giBlobs). Sub-blobs are addressed by their canonical keys (the
    // vfs paths the standalone blobs ride), so loaders consume the
    // unpacked bytes unchanged — the LEVEL owns the data; the
    // scene-stem bake-file association dies at the pak level.
    // ORDERING: this runs AFTER the pak file write + ::tour::AppendPakBlobs —
    // the scene sub-blob comes straight out of the WRITTEN pak (the
    // index-0 "#scene" entry), never a second serialize (the cluster
    // was consumed by the main SerializeClusters; serializing again
    // double-registers URIs — the access violation the first cut hit).
    std::vector<smvk::LevelSubInput> levelSubs;
    for (auto& [vfsPath, ktx] : cubemapKtx)
        levelSubs.push_back({tour::PakAssetKind::Texture, vfsPath, std::span<const uint8_t>(ktx)});
    for (auto& [vfsPath, bytes] : giBlobs)
        levelSubs.push_back(
            {tour::PakAssetKind::Texture, vfsPath, std::span<const uint8_t>(bytes)});
    const auto serializeStageEnd = std::chrono::steady_clock::now();
    std::string finishErr;
    if (!writer.FinishFile(&finishErr)) {
        tool::err() << "Pak write failed: " << finishErr << std::endl;
        return 1;
    }
    const auto packFinalizeEnd = std::chrono::steady_clock::now();
    tool::out() << "[CookProfile] assembly/pre-serialization "
                << std::chrono::duration<double>(serializeStageStart - t0).count()
                << "s, serializer+content staging "
                << std::chrono::duration<double>(serializeStageEnd - serializeStageStart).count()
                << "s, pak finalize "
                << std::chrono::duration<double>(packFinalizeEnd - serializeStageEnd).count()
                << "s\n";

    // Level append: read the scene blob back from the JUST-WRITTEN pak
    // (the exact bytes the standalone scene blob rides), pack it + the
    // data sub-blobs above, append the level blob to the pak file
    // (::tour::AppendPakBlobs keeps the image valid at every step).
    if (!args.levelName.empty()) {
        // File-backed read-back: OpenFile reads only the header + footer +
        // TOC; Payload() fetches the scene blob page positionally (the
        // reader caches it, so the span stays valid for its lifetime).
        std::string lOpenErr;
        auto pakReader = tour::PakReader::OpenFile(args.outPak, lOpenErr);
        if (!pakReader) {
            tool::err() << "Level read-back failed: " << lOpenErr << std::endl;
            return 1;
        }
        const tour::PakTocEntry* sceneEntry = nullptr;
        for (const tour::PakTocEntry* e : pakReader->BlobsOfKind(tour::PakAssetKind::Scene))
            if (!sceneEntry || e->path < sceneEntry->path)
                sceneEntry = e; // "#scene" sorts first
        std::vector<smvk::LevelSubInput> subs;
        if (sceneEntry)
            subs.push_back({tour::PakAssetKind::Scene, "scene", pakReader->Payload(*sceneEntry)});
        else
            tool::err() << "Level: no scene blob in the pak - packing"
                           " a data-only level\n";
        for (const smvk::LevelSubInput& s : levelSubs)
            subs.push_back(s);
        std::vector<uint8_t> levelBlob;
        if (!smvk::BuildLevelBlob(args.levelName, "scene", subs, levelBlob)) {
            tool::err() << "Level blob build failed" << std::endl;
            return 1;
        }
        const std::string levelPath = "levels/" + args.levelName + ".level";
        std::vector<std::pair<std::string, std::span<const uint8_t>>> append;
        append.emplace_back(levelPath, std::span<const uint8_t>(levelBlob));
        std::vector<tour::PakAppendInfo> appendInfo;
        std::string appendErr;
        if (!tour::AppendPakBlobs(
                args.outPak, tour::PakAssetKind::Level, append, appendInfo, appendErr)) {
            tool::err() << "Level append failed: " << levelPath
                        << (appendErr.empty() ? "" : ": " + appendErr) << std::endl;
            return 1;
        }
        tool::out() << "Level '" << args.levelName << "' packed: " << subs.size()
                    << " sub-blob(s) (" << (sceneEntry ? 1 : 0) << " scene, " << cubemapKtx.size()
                    << " cubemap row(s), " << giBlobs.size() << " GI) -> " << levelPath << "\n";
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();

    tool::out() << "Cooked " << (args.inVfs.empty() ? "(terrain-only)" : args.inVfs)
                << (args.inVfsList.size() > 1
                        ? " +" + std::to_string(args.inVfsList.size() - 1) + " more artifact(s)"
                        : (!args.tour.empty() ? " (tour definition)" : ""))
                << " -> " << args.outPak << "\n"
                << "  scenes=" << sceneNames.size() << " meshes=" << stats.meshes
                << " materials=" << stats.materials << " textures=" << stats.textures << " ("
                << stats.textureBytes << " B)"
                << " digested=" << stats.digestedTextures << " nodes=" << stats.nodes
                << " lights=" << stats.lights << " cameras=" << stats.cameras
                << " gi=" << stats.giBindings << " cubemaps=" << cubemapKtx.size() << " terrain=" <<
        [&] {
            size_t n = 0;
            for (const auto& e : writer.Entries()) {
                if (e.kind == tour::PakAssetKind::Terrain)
                    ++n;
            }
            return n;
        }()
                << " pak=" << std::filesystem::file_size(std::filesystem::path(args.outPak)) << " B"
                << " staticRoots=" << stats.staticRoots << " meshleted=" << stats.meshesWithMeshlets
                << "/" << stats.meshes << " meshes," << stats.meshletCount << " meshlets"
                << " compressed=" << writer.CompressedEntryCount() << "/" << writer.EntryCount()
                << (args.compress ? " (lz4)" : " (raw)") << " in " << secs << "s\n";

    // Meshlet fill distribution (cook-time diagnostic): how the partitioner
    // actually fills the 64v/124t budget across the whole scene. Percentiles
    // come from a sorted copy; the percentage-at-limit figures show how often
    // the vertex/triangle caps bind.
    if (!stats.meshletVerts.empty()) {
        auto sorted = stats.meshletVerts;
        std::sort(sorted.begin(), sorted.end());
        auto sortedTris = stats.meshletTris;
        std::sort(sortedTris.begin(), sortedTris.end());
        auto pick = [](const std::vector<uint32_t>& v, double q) -> uint32_t {
            return v[static_cast<size_t>(q * (v.size() - 1) + 0.5)];
        };
        uint64_t vertSum = 0, triSum = 0;
        uint32_t atVertLimit = 0, atTriLimit = 0;
        for (size_t i = 0; i < stats.meshletVerts.size(); ++i) {
            vertSum += stats.meshletVerts[i];
            triSum += stats.meshletTris[i];
            if (stats.meshletVerts[i] >= smvk::kMeshletMaxVertices)
                ++atVertLimit;
            if (stats.meshletTris[i] >= smvk::kMeshletMaxTriangles)
                ++atTriLimit;
        }
        const double n = static_cast<double>(stats.meshletVerts.size());
        tool::out() << "  meshlet fill: n=" << stats.meshletCount
                    << " verts avg=" << (static_cast<double>(vertSum) / n)
                    << " med=" << pick(sorted, 0.5) << " p90=" << pick(sorted, 0.90)
                    << " p99=" << pick(sorted, 0.99) << " max=" << pick(sorted, 1.0)
                    << " | tris avg=" << (static_cast<double>(triSum) / n)
                    << " med=" << pick(sortedTris, 0.5) << " p90=" << pick(sortedTris, 0.90)
                    << " p99=" << pick(sortedTris, 0.99) << " max=" << pick(sortedTris, 1.0)
                    << " | atVertLimit=" << (100.0 * static_cast<double>(atVertLimit) / n)
                    << "% atTriLimit=" << (100.0 * static_cast<double>(atTriLimit) / n)
                    << "% trisPerVert="
                    << (static_cast<double>(triSum) / static_cast<double>(vertSum)) << "\n";
    }

    // Self-check: re-open the written file through the production reader
    // (header/footer/CRC/TOC validation + payload spot-checks). FILE-BACKED:
    // OpenFile reads ONLY the header + footer + TOC, and every Payload()
    // fetch is a positional page read — the same page-loading primitive the
    // runtime pager uses. We must NOT slurp the whole (multi-GB) image into
    // a std::vector; that is the exact O(pak) memory the streaming writer
    // just eliminated.
    std::optional<tour::PakReader> verifyReader;
    if (args.verify || args.dumpManifest) {
        std::string verr;
        auto reader = tour::PakReader::OpenFile(args.outPak, verr);
        if (!reader) {
            tool::err() << "Verify: ::tour::PakReader rejected: " << verr << std::endl;
            return 1;
        }
        verifyReader = std::move(reader);
    }
    if (args.verify && verifyReader) {
        const auto& reader = *verifyReader;
        size_t badPayloads = 0;
        if (settingsPacked) {
            const auto* entry = reader.Find(tour::PakAssetKind::Settings, tour::kPakSettingsPath);
            if (!entry) {
                tool::err() << "Verify: missing settings.ini" << std::endl;
                return 1;
            }
            try {
                (void)tour::SettingsRegistry::ParseBytes(reader.Payload(*entry));
            } catch (const std::exception& e) {
                tool::err() << "Verify: settings.ini: " << e.what() << std::endl;
                return 1;
            }
        }
        size_t digested = 0;
        for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Texture)) {
            tour::PakTexturePayload p;
            // v4 digested shape first (validates digest + tail section),
            // legacy/digest-less fallback second — mirrors the runtime
            // split in DeserializeCluster.
            if (tour::ParseTexturePayloadV4(reader.Payload(*e), p)) {
                ++digested;
                // Digest sanity: kind + tail split must parse.
                smvk::TextureStreamMeta meta{};
                if (!tour::ParseTextureDigest(p.digest, meta))
                    ++badPayloads;
            } else if (!tour::ParseTexturePayload(reader.Payload(*e), p))
                ++badPayloads;
        }
        tool::out() << "  verify: entries=" << reader.EntryCount()
                    << " meshes=" << reader.BlobsOfKind(tour::PakAssetKind::Mesh).size()
                    << " materials=" << reader.BlobsOfKind(tour::PakAssetKind::Material).size()
                    << " textures=" << reader.BlobsOfKind(tour::PakAssetKind::Texture).size()
                    << " digested=" << digested
                    << " cameras=" << reader.BlobsOfKind(tour::PakAssetKind::Camera).size()
                    << " scene=" << reader.BlobsOfKind(tour::PakAssetKind::Scene).size()
                    << (badPayloads ? " BAD PAYLOADS!" : " OK") << "\n";
        if (badPayloads) {
            tool::err() << "Verify: " << badPayloads << " malformed texture payload(s)\n";
            return 1;
        }
    }

    // No external manifest: the dump is printed straight from the pak TOC/blobs.
    if (args.dumpManifest && verifyReader) {
        DumpManifestFromPak(*verifyReader);
    }

    outPakCleanup.committed = true;
    return 0;
}

} // namespace paktool

// The CLI stays a thin interface over the library (same argv, same
// output, same exit codes). The lib build (PAK_LIB_BUILD, linked
// into the editor) excludes main.
#ifndef PAK_LIB_BUILD
int main(int argc, char** argv) {
    // Unbuffered pipe output: hosts tailing this process through a
    // pipe stream each line live. Without this, stdout stays
    // block-buffered when piped and no progress appears until the
    // cook finishes (looks stuck).
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
    paktool::Args args;
    if (!paktool::ParseArgs(argc, argv, args)) {
        paktool::Usage();
        return 2;
    }
    paktool::PakArgs c;
    c.contentDir = args.contentDir;
    c.inVfsList = args.inVfsList;
    c.inVfs = args.inVfs;
    c.tour = args.tour;
    c.worlds = args.worlds;
    c.mapFile = args.mapFile;
    c.registryDir = args.registryDir;
    c.outPak = args.outPak;
    c.dumpPak = args.dumpPak;
    c.dumpNodes = args.dumpNodes;
    c.dumpManifest = args.dumpManifest;
    c.verify = args.verify;
    c.compress = args.compress;
    c.lz4Accel = args.lz4Accel;
    c.meshopt = args.meshopt;
    c.overdraw = args.overdraw;
    c.autoKtx = args.autoKtx;
    c.ignoreVfs = args.ignoreVfs;
    c.levelName = args.levelName;
    c.terrainDir = args.terrainDir;
    c.sunAzimuth = args.sunAzimuth;
    c.sunElevation = args.sunElevation;
    c.sunIntensity = args.sunIntensity;
    c.skyIntensity = args.skyIntensity;
    c.sunColor = args.sunColor;
    c.giProbes = args.giProbes;
    c.ddgiPages = args.ddgiPages;
    c.contentSet = args.contentSet;
    c.excludeVfsPaths = args.excludeVfsPaths;
    c.soundIds = args.soundIds;
    c.schemaFiles = args.schemaFiles;
    c.shaderDir = args.shaderDir;
    c.shaderList = args.shaderList;
    try {
        return paktool::Run(c);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "\n[Pak] UNCAUGHT EXCEPTION: %s\n", e.what());
        std::fflush(stderr);
        return 1;
    } catch (...) {
        std::fprintf(stderr, "\n[Pak] UNCAUGHT NON-STD EXCEPTION\n");
        std::fflush(stderr);
        return 1;
    }
}
#endif
