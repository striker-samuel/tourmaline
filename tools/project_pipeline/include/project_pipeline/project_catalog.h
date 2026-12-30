// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// THE GENERATED project.h (content as code): the resolved BuildPlan +
// the ASSET DATABASE's content-id registry (assets.db — ONE AND THE
// SAME store as the asset directory, the owner's call: no separate
// .tourids file, identity lives with identity) become a pure constexpr
// C++ catalog. Game code programs against stable IDs (ids belong to
// ASSETS — GUIDs — never paths: renames keep the id + the original
// symbol); the paks carry the same content. The header is
// GENERATION-STAMPED (timestamp + generation counters + a content
// hash, all constexpr — cheap version control for asset time): the
// stamp moves ONLY on a generation EVENT (any change to the emitted
// text, the explicit <Name>_stamp refresh, or a recipe build that
// moved the fingerprints). An unchanged generation re-emits
// byte-identical text, so write-only-on-change keeps holding and
// nothing that includes the header recompiles.
//
// The identity ladder per entity (the GUID the registry keys on):
//   scene  — the .tour's .meta sidecar (minted + adopted on first
//            generation when absent; the sidecar travels with the file,
//            so a renamed scene keeps its identity)
//   mesh   — the family manifest's source GUID (the .gltf.meta that
//            doubles as the imported family's sidecar — SourceAssetGuid)
//   texture— the file's .meta sidecar (minted + adopted when absent)
//
// Deleted assets TOMBSTONE (the registry row keeps id+symbol reserved,
// active=0, absent from the catalog). New assets allocate the kind
// range's next free id — monotonic, never reused. The catalog reflects
// the LAST generation; regenerating another recipe re-activates its
// rows (ids are never lost across recipes in one project).

#include <array>
#include <map>
#include <string>
#include <vector>

#include <Engine/Scene/node_schema.h>
#include <artifact_cache/assetdb.h>

#include "build_plan.h"
#include "project.h"

namespace tour {
class ContentRegistry;
}

namespace smvk::project {

struct CatalogEntry {
    uint64_t id = 0;
    std::string symbol; // the C++ identifier (stable from first assign)
    std::string path;   // project-relative (the plan's identity — the
                        // runtime pairs it with the pak + the manifest)
    std::string pak;    // the owning pak id
    std::string kind;   // Canonical catalog kind name (also retained on tombstones).
};

struct ProjectCatalog {
    std::string projectName;
    uint64_t projectId = 0; // stable from the project identity
    // The namespaces (the registry's kind ranges): scenes 0x1xxx,
    // textures 0x2xxx, meshes 0x3xxx, sounds 0x4xxx — sorted by id,
    // deterministic.
    std::vector<CatalogEntry> scenes;
    std::vector<CatalogEntry> textures;
    std::vector<CatalogEntry> meshes;
    std::vector<CatalogEntry> sounds;
    // PROJECT-AUTHORED SHADER assets (the 0x5xxx range — compiled .spv
    // the project owns; the ENGINE-NATIVE set never appears here: it
    // rides engine-shaders.pak, build-owned, outside every recipe).
    std::vector<CatalogEntry> shaders;
    // GI bake SETS (the 0x6xxx range — .givolumemanifest files: a
    // baked lighting set of one or more GI volumes; the runtime loads
    // them by GiKey through AssetManager::LoadGI and can blend two
    // resident sets — see docs/content_as_code.md).
    std::vector<CatalogEntry> gi;
    // AUTHORED AUDIO GRAPHS (the 0x7xxx range — .audiograph files: the
    // audio system's node-graph + cue asset, docs/audio_graph.md). The
    // header emits project::audiographs::* AudioGraphKey constants
    // PLUS per-cue constants (project::audiocues::<graph>_<cue>,
    // bundling (graph id, cue ordinal) — parsed at catalog time from
    // the authored text, OUTSIDE the catalog ABI like the query
    // metadata).
    std::vector<CatalogEntry> audiographs;
    std::vector<CatalogEntry> spritesets;
    std::vector<CatalogEntry> statemachines; // 0x9xxx
    std::vector<CatalogEntry> navmeshes;     // 0xAxxx
    std::vector<CatalogEntry> shapes;        // 0xBxxx
    std::vector<CatalogEntry> skyboxes;      // 0xCxxx
    std::vector<CatalogEntry> effects;       // 0xDxxx
    // Active buckets in ABI order. Each view borrows this catalog. Keep
    // names, kind bytes and row selection together across both language
    // bindings, the deployment fingerprint, #ids and CLI inspection.
    struct Bucket {
        uint8_t kind;
        const char* type;
        const char* ns;
        const char* cName;
        const std::vector<CatalogEntry>& entries;
    };
    [[nodiscard]] std::array<Bucket, 13> Buckets() const;

    // The per-graph CUE tables (parsed from the authored text at
    // catalog time — the same loud-validation discipline as the schema
    // collection): cue names in authored (ordinal) order, id-sorted
    // with the bucket. The header's project::audiocues constants ride
    // these; a malformed graph fails the ids pass, never packs.
    struct AudioGraphCueTable {
        uint64_t id = 0;               // the graph asset's catalog id
        std::string symbol;            // the graph's emitted symbol
        std::vector<std::string> cues; // cue names, authored order
    };
    std::vector<AudioGraphCueTable> audiographCues;
    // (id, file) in plan (mount) order — paks are named entities, not
    // id carriers: renaming a package updates this table; asset ids
    // stay.
    std::vector<std::pair<std::string, std::string>> paks;
    // The TOMBSTONED identities (assets.db rows the plan no longer
    // carries — deleted assets; active=0, ids+symbols reserved
    // forever, never reused). The header emits them as the `retired`
    // namespace (historical typed symbols, values preserved) + the
    // compile-time IsRetired/IsActive queries; they stay OUT of the
    // active namespaces and the published manifests. Re-adding the
    // asset with its original GUID re-activates the SAME id+symbol.
    std::vector<CatalogEntry> retired;
    // THE PROJECT'S NODE SCHEMAS (Engine/Scene/node_schema.h — the
    // authored .nodeschema files under the project's content tree):
    // the header emits them as `project::types` PODs whose layout is
    // ASSERTED equal to the cooked value blocks the scene's v19
    // schema-association rows carry ("compile types; cook values").
    // A schema edit is catalog SEMANTICS — the content hash folds it
    // (a generation event, never a silent re-emit).
    std::vector<NodeSchema> schemas;
    std::vector<std::string> schemaFiles;
    // Cook-only inputs have no gameplay identity. Keep their digest out
    // of the stable-ID catalog and compare it per published package.
    std::map<std::string, std::string> cookInputs;
    uint64_t entryScene = 0; // the scenes:: namespace id (0 = none)
};

// Enumerate exactly the flat pages named by a DDGI manifest. A missing
// manifest is allowed before a first bake. The build requires it on disk.
bool ListDdgiInputs(const std::string& directory,
                    std::vector<std::string>& files,
                    std::string& err);

// Collects + parses every .nodeschema file under the project's root
// (recursive; the project IS the content tree) into `out`, id-sorted.
// False + err (with the file + line) on any malformed file — the ids
// pass fails LOUDLY, never skips a schema.
[[nodiscard]] bool CollectNodeSchemas(const std::string& projectRoot,
                                      std::vector<NodeSchema>& out,
                                      std::string& err,
                                      std::vector<std::string>* dependencies = nullptr);

// ---- THE COMPILED STATIC PLANS (Phase 6; the private header) --------
// No matching cook yet. PlansPakCount = 0 refuses any deployed set.
[[nodiscard]] std::string EmptyPlansHeader();

// Emits `project_plans.h` (the HEADER_DIR beside project.h — PRIVATE,
// never part of the game-facing catalog): one tour::MeshPlanRef
// constant per mesh asset (the pak mount index + the family's BASE
// slot + the .geometry identity — the SMP8 slot addressing, never a
// TOC position or a runtime path join), plus PlansPakCount +
// PlansLayoutHash (the fold of every assumption the compiled reads
// make: the pak list + each pak's slot table + the mesh-plan join —
// the publish digest is excluded so a payload-only update is compatible).
//
// `pakDir` is the published-paks directory (the manifest's [paks]
// names are the content-addressed files). NO paks on disk at all
// (a fresh tree before the first build) emits the EMPTY header
// (PlansPakCount 0 — the gate refuses any deployed pak against it);
// With publishedFiles, use the manifest's exact names and mount order.
// Every listed pak is then required, even if none can be opened.
// Without a manifest, plain recipe outputs support direct/unpublished use.
// A catalog mesh whose family the pak's mesh plan does not carry
// fails loudly (a version skew — never a silent skip).
[[nodiscard]] bool EmitPlansHeader(const ProjectCatalog& c,
                                   const std::string& pakDir,
                                   std::string& text,
                                   std::string& err,
                                   const std::vector<std::string>* publishedFiles = nullptr);

// ---- the generation stamp + the EOF metadata -----------------------
// project.h is TWO artifacts in one file: the constexpr C++ catalog
// (the compiler's) and, appended after the C++ section, a
// machine-readable COMMENT block (TOURMALINE-METADATA-BEGIN/END — the
// tools'). The comment is never coded against; it carries the
// generation stamp + the last generation's file fingerprints. The
// fingerprints are the VERIFIED content hashes (every source hashed
// from bytes on every run — the previous records are the staleness
// witness for the cook-state rules and the byte-equality the no-op
// probe compares, NEVER a carry that skips rehashing: metadata hints
// do not prove byte equality).
struct GenerationStamp {
    uint64_t generation = 0; // 1-based; increments every generation event
    uint64_t timestamp = 0;  // unix seconds of the generation event
    // fnv1a64, 16 hex — the CATALOG SEMANTICS only (name, project id,
    // ids, symbols, paths, pak table, entry scene). A texture repixel
    // keeps this hash; the EOF asset record carries the new file hash.
    std::string contentHash;
};

// One asset source's fingerprint (the EOF [assets] record, keyed by
// the STABLE content id — never array position).
struct AssetFingerprint {
    uint64_t id = 0;
    std::string path;   // project-relative (the catalog identity)
    std::string pak;    // the owning pak id
    int64_t mtime = -1; // unix seconds (-1 = the source is missing)
    uint64_t size = 0;
    std::string hash; // "fnv1a64:<16hex>"; empty when missing
};

// One published pak's fingerprint (the EOF [paks] record). `state` is
// the cook-state CLAIM, never a content proof:
//   verified — the recipe build wrote + verified + policed this exact
//              pak (the build-side header re-stamp), or nothing
//              changed since a generation that said so
//   stale    — an asset of the pak is unpublished, changed since the
//              last generation, or newer than the pak file
//   missing  — no published pak file found for the pak id
struct PakFingerprint {
    std::string file; // the published (content-addressed) file name
    int64_t mtime = -1;
    uint64_t size = 0;
    std::string hash;   // "fnv1a64:<16hex>"; empty when missing
    std::string state;  // verified | stale | missing
    std::string inputs; // digest at the last successful cook
    std::string owner;  // recipe pak id, including metadata-only packages
};

// The previous header's EOF metadata (the generator's generation
// ledger + the cook-state witness). `present` is false for a missing
// file, a pre-stamp header, or an UNKNOWN metadata version — every
// one of those reads as "cache empty, scan fresh" (never an unsafe
// reuse). NOTE: the asset records are DIAGNOSTICS + staleness
// witnesses, never freshness proof — freshness is the CONTENT HASH
// (see FingerprintFile), recomputed from bytes on every run.
struct HeaderMetadata {
    bool present = false;
    uint64_t generation = 0;
    uint64_t timestamp = 0;
    std::string contentHash;
    std::map<uint64_t, AssetFingerprint> assets; // keyed by content id
    std::map<std::string, PakFingerprint> paks;  // keyed by file name
};

// Reconcile the resolved assets with the registry. A read-only database
// selects inspection mode, which requires existing identities and never
// mints sidecars, allocates IDs or changes active flags.
bool GenerateProjectCatalog(const Project& project,
                            const BuildPlan& plan,
                            smvk::cache::AssetDatabase& db,
                            ProjectCatalog& out,
                            std::vector<std::string>& contentDeps,
                            std::string& err);

// The catalog semantics fingerprint (see GenerationStamp::contentHash).
[[nodiscard]] std::string ComputeCatalogContentHash(const ProjectCatalog& c);

// The generated identity fingerprint folds (id, kind, path) in ABI order.
// Runtime discovery computes the same value from each package's #ids rows.
[[nodiscard]] uint64_t CatalogFingerprintOf(const ProjectCatalog& c);

// The header text (pure — the caller decides where it lands): the C++
// catalog + the stamp + the EOF metadata comment. Byte-deterministic
// for the same inputs (the timestamp is an INPUT here;
// ComposeProjectHeader is the entry that decides it).
// C11 companion to the generated project.h. Uses the same ProjectCatalog
// rows, IDs, package ordering and CatalogFingerprintOf; no C++ types in
// the output. Its GenerationStamp comes from ComposeProjectHeader.
[[nodiscard]] std::string EmitProjectCHeader(const ProjectCatalog& c, const GenerationStamp& stamp);

[[nodiscard]] std::string EmitProjectHeader(const ProjectCatalog& c,
                                            const GenerationStamp& stamp,
                                            const std::vector<AssetFingerprint>& assets,
                                            const std::vector<PakFingerprint>& paks);

// Read a header file's EOF metadata (a missing file is NOT an error:
// out.present stays false). An unknown metadata version also reads as
// absent — a fresh scan, never a stale-cache reuse.
bool ReadProjectHeaderMetadata(const std::string& path, HeaderMetadata& out, std::string& err);

// stat one file (unix-seconds mtime + size). A missing file is not an
// error (mtime=-1, size=0); false is a real stat failure only.
bool StatFile(const std::string& absPath, int64_t& mtime, uint64_t& size, std::string& err);

// stat + hash one file: the VERIFIED content fingerprint. The hash is
// ALWAYS computed from the file's bytes — matching size + mtime is
// NEVER accepted as proof of unchanged content (a preserved-timestamp
// or backdated same-size edit must be detected; mtime/size ride the
// EOF records as diagnostics and demotion hints only, never as
// freshness). A missing file is not an error (mtime=-1, size=0, hash
// empty).
bool FingerprintFile(const std::string& absPath,
                     int64_t& mtime,
                     uint64_t& size,
                     std::string& hash,
                     std::string& err);

// The catalog's asset fingerprints (kind order, id-sorted — the
// emission order), every source hashed from bytes.
bool CollectAssetFingerprints(const Project& project,
                              const ProjectCatalog& catalog,
                              std::vector<AssetFingerprint>& out,
                              std::string& err);

// Discover published files through their own #ids tables. Results follow
// catalog.paks order. A refresh preserves verification only when the last
// verified file, its bytes, ownership and source fingerprints still match.
// With a selected release, only its mounted records participate.
bool DiscoverPakFingerprints(const std::string& pakDir,
                             const ProjectCatalog& catalog,
                             const std::vector<AssetFingerprint>& assets,
                             const HeaderMetadata& prev,
                             std::vector<PakFingerprint>& out,
                             std::string& err,
                             const tour::ContentRegistry* release = nullptr);

// THE stamp-policy entry — both writers (the ids command and the
// recipe build) go through here. Composes the new header text against
// the file at `path` (absent/legacy = generation 1):
//   unchanged content + unchanged fingerprints + !forceStamp
//     -> byte-identical text, changed=false (the caller's
//        write-only-on-change then never touches the file)
//   any change, or forceStamp (the <Name>_stamp target)
//     -> a NEW GENERATION: timestamp=now, generation=prev+1
void ComposeProjectHeader(const ProjectCatalog& c,
                          const std::vector<AssetFingerprint>& assets,
                          const std::vector<PakFingerprint>& paks,
                          const std::string& path,
                          bool forceStamp,
                          std::string& text,
                          GenerationStamp& stamp,
                          bool& changed);

struct ProjectOutput {
    std::string path;
    std::string text;
};

// Prepare and close all changed outputs first, then replace each file by
// same-filesystem rename in order. The release pointer, if present, goes
// last. On failure roll back earlier replacements. No cross-file atomicity
// is promised for process termination or power loss.
bool PublishProjectFiles(const std::vector<ProjectOutput>& outputs, std::string& err);

// Write-only-on-change: reads the existing file and writes only when
// the text differs (an unchanged catalog never touches the mtime, so
// nothing that includes the header recompiles). True + wrote=false
// when the file already matched.
bool WriteProjectHeaderIfChanged(const std::string& path,
                                 const std::string& text,
                                 bool& wrote,
                                 std::string& err);

} // namespace smvk::project
