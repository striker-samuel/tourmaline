// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// THE MESH IMPORTER: glTF -> the engine-native MESH ARTIFACT family
// (Unity-style preprocessed assets). This is the ONLY glTF-aware import
// surface in the codebase — every consumer downstream (editor sessions,
// PakCooker, GiBaker, ApplySceneReferences) builds from the ARTIFACTS:
//
//   cameras, materials, lights, geometry, animations — ALL of it rides
//   the derived asset set; the glTF never parses outside this module.
//
// Importing a glTF writes PREPROCESSED assets next to the source (the
// glTF itself stays as the container/source of truth):
//
//   <stem>.geometry               — the DATA BLOB: the whole scene graph
//                                  (hierarchy, raw TRS as authored, node
//                                  names, static/lightmap/fade flags, light/
//                                  camera defs) + the geometry blobs (the
//                                  packed SoA GPU heap streams — the same
//                                  layout the pak cooker stores) +
//                                  per-instance MATERIAL ASSET GUID
//                                  bindings. The ".mesh" name is the
//                                  HIGHER asset's now: a scene-placeable
//                                  mesh (geometry + material) the asset
//                                  browser drag-drops into viewports.
//   <stem>.mat<idx>_<name>.material — one per glTF material: the PBR
//                                  values + texture refs (image files
//                                  beside the glTF, as-authored URIs).
//   <stem>.anim<idx>_<name>.anim — one per glTF animation (the .tourAnim
//                                  format; tracks target the .geometry's
//                                  node ids — same deterministic import).
//   <stem>.gltf.meta             — the MANIFEST: the glTF's GUID + every
//                                  derived asset (kind, file, GUID,
//                                  source index). GUIDs are STABLE:
//                                  re-importing keeps them (matched by
//                                  kind+source index), so scenes
//                                  referencing the assets never break;
//                                  new sources get fresh GUIDs, removed
//                                  ones drop (scenes report them).
//
// The editor's scene (.tour) references these ASSETS by GUID (the root
// source points at the .geometry; the .geometry binds its .material
// GUIDs); the glTF never opens as a scene — a .gltf OPEN in the editor
// routes through the importer (derive-if-stale beside the source) and
// the session records the .geometry. The asset browser shows the glTF
// as a FOLDER of the derived assets.

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include <Engine/App/world_page.h>
#include <Engine/Asset/meshlet.h>
#include <Engine/Asset/touranim.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Scene/scene.h>
#include <source_import/source_scene.h>

namespace tinygltf {
class Model;
}

namespace smvk {
class ResourceManager; // GPU-load context (ImportMaterialAssetToCluster)
} // namespace smvk

namespace smvk::assets {

enum class AssetKind : uint8_t { Geometry = 0, Material = 1, Anim = 2 };

inline const char* AssetKindName(AssetKind k) {
    switch (k) {
    case AssetKind::Geometry:
        return "geometry";
    case AssetKind::Material:
        return "material";
    case AssetKind::Anim:
        return "anim";
    }
    return "?";
}

// One manifest entry (a derived asset of the glTF).
struct AssetEntry {
    AssetKind kind = AssetKind::Geometry;
    std::string file;     // file NAME next to the glTF (no dirs)
    std::string guid;     // 32-hex asset GUID (stable across reimports)
    std::string name;     // the LOGICAL identity key (the material/
                          // anim display name — never empty; unnamed
                          // glTF assets carry index-derived fallbacks)
    int sourceIndex = -1; // glTF material/animation index (row key +
                          // the unnamed-asset fallback; NOT the
                          // identity — the name is)
};

// The glTF's manifest (the <stem>.gltf.meta).
struct AssetManifest {
    std::string guid;   // the glTF asset's GUID (the .meta identity)
    std::string source; // the glTF file NAME (display + reimport)
    // The ORIGINAL SOURCE FILE's content identity (32-hex, derived from the
    // glTF bytes — see SourceAssetGuid). Registered in the .meta so the
    // artifact family always knows the exact source content it came from:
    // a from-zero re-import reproduces it anywhere, and staleness/matching
    // can key on CONTENT (the mtime rule alone misfires on copies that
    // preserve or reorders mtimes). Empty on legacy metas (pre-digest).
    std::string sourceDigest;
    // The IMPORT FINGERPRINT (32-hex — ImportFingerprintFor): the settings
    // + implementation revisions the artifacts were derived under. The
    // CONTENT digest above answers "did the source change"; this answers
    // "would we derive the same artifact" (a LOD-ratio change or a
    // processor revision bump re-derives even with byte-identical
    // sources). Empty on legacy metas (pre-fingerprint).
    std::string importFingerprint;
    std::string stem; // the asset file stem ("<stem>.geometry" etc.)
    std::vector<AssetEntry> entries;
};

// ---- partitioned-family helpers (P1) --------------------------------------
// A partitioned family records its geometry as geometry.<part> rows
// (sourceIndex = the part ordinal); a single-file family keeps the legacy
// geometry= row (sourceIndex == -1). The authoring layer stays agnostic of the
// parts: it references one logical asset, and the runtime/build resolves the
// parts through these manifest rows.
inline bool IsPartitionedFamily(const AssetManifest& m) {
    for (const AssetEntry& e : m.entries)
        if (e.kind == AssetKind::Geometry && e.sourceIndex >= 0)
            return true;
    return false;
}

// The .geometry part file NAMES of a partitioned family, ordered by part
// ordinal. Empty for an unsplit family (the single geometry= row).
inline std::vector<std::string> GeometryPartFiles(const AssetManifest& m) {
    std::vector<std::pair<int, std::string>> parts;
    for (const AssetEntry& e : m.entries)
        if (e.kind == AssetKind::Geometry && e.sourceIndex >= 0)
            parts.emplace_back(e.sourceIndex, e.file);
    std::sort(parts.begin(), parts.end());
    std::vector<std::string> files;
    files.reserve(parts.size());
    for (auto& [idx, f] : parts)
        files.push_back(std::move(f));
    return files;
}

// The .geometry part file PATHS of a partitioned family, resolved beside the
// .geometry reference (probes <stem>.<ext>.meta for the known source
// extensions — USD first, the same sidecar search ApplySceneReferences uses).
// Empty when the family is unsplit or has no manifest. The recipe/cook
// resolvers list these when the single <stem>.geometry is absent.
std::vector<std::string> PartitionedPartFiles(const std::filesystem::path& geometryPath);

// ---- .material (the material asset) --------------------------------------
// The PBR values (no pool handles — a scene binds them) + texture refs
// (image files beside the glTF, as-authored glTF URIs; srgb flags by the
// glTF texture slot convention: baseColor/emissive are sRGB, the rest
// linear). Empty path = unbound slot.
struct MaterialAsset {
    std::string guid;
    std::string name;
    tour::MaterialCreateInfo info{};
    struct TexRef {
        std::string path;
        bool srgb = false;
    };
    TexRef baseColor;
    TexRef metallicRoughness;
    TexRef normalTex;
    TexRef occlusion;
    TexRef cavity;
    std::string packingSource;
    std::string packingSignature; // exact normalized .tourrecipe rule // recipe rule origin, empty
                                  // for native glTF
    int channelSelectors = -1;    // material output channel metadata
    TexRef emissiveTex;
};

// Deterministic image-channel composer shared by project import and cook.
// A source with an empty path provides its constant byte (0..255).
// All nonconstant images must be equally sized; no implicit UV resampling.
// Output is a linear or sRGB PNG as chosen by the material texture slot.
struct PackedImageChannel {
    std::filesystem::path path;
    int component = 0;      // 0=R, 1=G, 2=B, 3=A
    uint8_t constant = 255; // used when path is empty
};
bool ComposeMaterialImage(const std::filesystem::path& output,
                          const std::array<PackedImageChannel, 4>& channels,
                          std::string& err);

// ---- .texture (the texture asset) -----------------------------------------
// A user-authored TEXTURE ASSET: an import-settings record + a source
// image reference (the file format mirrors .material: key=value text).
// The import settings drive the LDR -> KTX2 conversion (colorspace picks
// the transfer, format the payload: RGBA8 or a BCn target, mipLevels
// clamps the generated chain); the sampler rows (filter/wrap) ride the
// cluster's per-texture sampler registration into the cooked pak. A
// KTX2 SOURCE pre-decided all of that in its header: those fields read
// READ-ONLY in the inspector (ProbeTextureSource reports the header
// facts) and the import passes the payload through verbatim.
// Identity: the guid rides the file (inline, the .material convention)
// AND the <file>.meta sidecar (the assetdb's adoption path; the editor
// writes both at creation, see EditorApp::CreateTextureAsset). Material
// tex refs may point at a .texture file: the import routes through its
// settings (its colorspace wins over the ref's srgb flag).
struct TextureAsset {
    std::string guid;
    std::string name;
    std::string source; // image file beside the .texture (png/jpg/
                        // jpeg/tga/bmp/ktx2; POSIX-relative path)
    int colorspace = 0; // 0 = sRGB (color), 1 = linear (data): the
                        // FileNode convention; KTX2 sources: read-only
    int format = 0;     // KtxEncodeFormat value (0 = rgba8); KTX2
                        // sources: read-only (the file's payload)
    int mipLevels = 0;  // 0 = auto (the full chain), N = clamp to N;
                        // KTX2 sources: read-only (the file's chain)
    int wrap = 0;       // 0 = repeat, 1 = clamp-edge, 2 = mirrored
                        // repeat (S+T; the FileNode convention)
    int filter = 0;     // 0 = linear, 1 = nearest (mag+min)
};
bool LoadTextureAsset(const std::filesystem::path& path, TextureAsset& out, std::string& err);
bool LoadTextureAssetText(const std::string& text, TextureAsset& out, std::string& err);
bool SaveTextureAsset(const std::filesystem::path& path, const TextureAsset& t, std::string& err);

// ---- .mesh (the scene-graph + geometry asset) ----------------------------
// Everything the world build needs: the hierarchy (RAW locals as the glTF
// authored them — the coordFix basis rides the scene root at load, same
// contract as the live import), the packed SoA geometry blobs (the GPU
// heap layout: PackedVertexPosition[] + PackedVertexShading[] + u32[]), and the per-node
// bindings: geometry instances (each with its MATERIAL ASSET GUID) +
// light/camera definitions.
struct MeshAsset {
    struct Node {
        int32_t parent = -1;
        int32_t level = 0;
    };
    std::vector<Node> nodes;
    std::vector<std::string> names;     // per node ("" = unnamed)
    std::vector<glm::mat4> locals;      // raw TRS as authored
    std::vector<uint8_t> staticRoot;    // per node (0/1)
    std::vector<uint8_t> noLightmap;    // per node (0/1)
    std::vector<uint8_t> ditherCloseup; // per node (0/1), inherited by children
    struct Instance {
        uint32_t node = 0;
        uint32_t geometry = 0;
        std::string materialGuid; // "" = unbound
    };
    std::vector<Instance> instances;
    struct LightDef {
        uint32_t node = 0;
        ::tour::SceneLight def{};
    };
    std::vector<LightDef> lights;
    struct CameraDef {
        uint32_t node = 0;
        ::tour::SceneCamera def{};
    };
    std::vector<CameraDef> cameras;
    struct Geometry {
        std::vector<tour::PackedVertexPosition> positions;
        std::vector<tour::PackedVertexShading> shading;
        // OPTIONAL lightmap stream parallel to positions/shading — the
        // split-packed SoA (the engine blob's marker 2): chartUv/chartId
        // words for every vertex; empty when the geometry is uncharted
        // (lightmaps deprecated — usually empty).
        std::vector<tour::PackedVertexLightmap> lightmap;
        std::vector<uint32_t> indices;
        std::vector<tour::Surface> surfaces;
        glm::vec3 aabbMin{0.0f};
        glm::vec3 aabbMax{0.0f};
        // Registry (the derivation's cluster registration): the mesh's
        // URI FRAGMENT ("mesh.N/prim.M") — the loader registers
        // "<mesh-path>#<fragment>" so cooks address it deterministically.
        std::string uriFragment;
        // Cooked meshlets (the derivation's meshlet pass; F3 + cooked
        // parity). Empty when none.
        smvk::CookedMeshlets meshlets;
        // Cooked lightmap binding (the COOK's lightmap bake writes these
        // back; import.exe leaves them empty). lmChunk = the atlas chunk
        // index (0xFFFFFFFF = uncharted); lmChartXforms parallels the
        // cook's chart indices (one float4 per chart: xy = scale,
        // zw = offset). The cluster restore stamps them onto the
        // StaticMesh so pak assembly needs no bake.
        uint32_t lmChunk = 0xFFFFFFFFu;
        std::vector<glm::vec4> lmChartXforms;
        // glTF skin stream (the Northlight data path), parallel to
        // positions/shading: the packed PackedSkinInfluences per vertex (mesh.h
        // binding 2). The BASE blobs carry it (the import post pass
        // filled the retained upload); LOD siblings stay static for now
        // (the runtime skinning slice owns per-LOD skin propagation).
        // Empty = a static mesh.
        std::vector<tour::PackedSkinInfluences> skin;
        // Optional impostor ray-tracing proxy: a view-independent triangle
        // soup (BakeImpostorProxy — six orthographic depth views combined)
        // that can replace the full mesh in the TLAS at far distance. The
        // streams are the exact heap layout (PackedVertexPosition + u32
        // indices) the RT builder uploads; empty = no proxy (the default).
        std::vector<tour::PackedVertexPosition> impostorPositions;
        std::vector<uint32_t> impostorIndices;
    };
    std::vector<Geometry> geometry;
    // The cluster's skeletal skin (the FIRST glTF skin won; the import
    // post pass filled it). The joint table is in the ASSET node space
    // (the node list below is a 1:1 copy of the import cluster's scene,
    // so the joint ids ARE asset node indices); BuildFromMeshAsset
    // remaps them through its node mapping on restore. hasSkeleton
    // false = no skinned blobs.
    tour::Skeleton skeleton;
    bool hasSkeleton = false;
    // LOD chains, PARALLEL to geometry (per base blob): the derived
    // sibling blobs ("<fragment>/lodK"). Loaded as cluster meshes (not
    // node-attached) + RegisterMeshLod entries — F5 + distance LODs
    // survive the preprocessed path.
    struct LodSibling {
        Geometry geo{};        // the sibling blob (own uri fragment)
        uint32_t lodIndex = 1; // 1-based (0 = the base)
        float simplifyError = 0.0f;
        float screenThreshold = -1.0f;
        uint32_t triCount = 0;
        float acmr = 0.0f;
        bool shadowOnly = false; // shadow-only proxy level (AABB box)
    };
    std::vector<std::vector<LodSibling>> lodChains;
};

// Derivation CONFIG (mirrors the editor import gates; defaults = the
// editor's on-by-default cook acceleration). shaderLods is the EXCEPTION:
// the per-material far-shading derivation (ShaderLodPolicy — the importer
// stamping allowFarVertexLit on opaque materials) is DEFAULT OFF; opt in to
// have fresh derivations carry far vertex-lit policies again. Explicit
// tour/material authoring (farVertexLit/farSpecular/farNormalMap) is
// unaffected — this gate only controls what the importer DERIVES.
//
// AUTHORITATIVE PREPROCESSING (the project pipeline contract): the LOD
// chain + meshlets are an IMPORT product — the .geometry carries them,
// cooks consume them and never re-decide. The chain settings (ratios +
// error) live HERE, are recorded in the manifest's import fingerprint
// (ImportFingerprintFor) and flow into MeshOptConfig inside
// DeriveNativeAssets; changing them changes the fingerprint and re-derives
// the artifact.
struct DeriveConfig {
    bool meshlets = true;    // TOURMALINE_EDITOR_MESHLETS parity
    bool lods = true;        // TOURMALINE_EDITOR_LODS parity
    bool shaderLods = false; // TOURMALINE_EDITOR_SHADERLODS parity (opt-in)
    // Spatial-locality meshlet builder (meshopt_buildMeshletsFlex, see
    // MeshletConfig): a positive splitFactor prefers spatially-local
    // meshlets over fully-packed ones (0 = classic packed builder).
    float meshletSplitFactor = 0.0f;
    uint32_t meshletMinTris = 0;
    // The LOD chain settings (MeshOptConfig::lodRatios/lodTargetError —
    // the cook's historical --lod-ratios/--lod-error defaults; now owned
    // by the import). Coarsest-last ratios vs LOD0; the error is the
    // relative meshopt_simplify budget (fraction of extents).
    std::vector<float> lodRatios{0.75f, 0.5f, 0.3f, 0.15f};
    float lodTargetError = 0.01f;
    // Opt-in shadow proxy LOD (default OFF): appends a 12-tri AABB box as the
    // coarsest LOD so the shadow pass's coarser pixel budget selects it at far
    // texel densities (the far cascades), never in the lit view. Rides the
    // derive fingerprint so toggling it re-derives.
    bool boxProxyLod = false;
    // Opt-in impostor ray-tracing proxy (default OFF). When enabled, the
    // derivation bakes a six-view depth proxy (BakeImpostorProxy) into each
    // static opaque geometry blob at `impostorResolution` per atlas tile; the
    // runtime may then swap the full mesh for the proxy in the ray-query TLAS
    // at far distance. The flag rides the derive fingerprint, so toggling it
    // re-derives. Gate is OFF because the RT selection + BLAS upload are
    // still behind TOURMALINE_IMPOSTOR at runtime (experimental).
    bool impostorProxy = false;
    uint32_t impostorResolution = 64; // per-view atlas tile (2..512)
};

struct DeriveStats {
    uint32_t materials = 0;
    uint32_t anims = 0;
    uint32_t geometryBlobs = 0;
    uint32_t instances = 0;
    uint32_t lights = 0;
    uint32_t cameras = 0;
    uint32_t impostorProxies = 0; // baked six-view depth proxies (sparse)
    // The ledger counters: keptGuids = identities CARRIED from the
    // previous manifest (by name); newGuids = fresh deterministic
    // mints (unknown names / from-zero imports); dropped = previous
    // entries whose names vanished from the source (retired, not
    // re-assigned).
    uint32_t keptGuids = 0;
    uint32_t newGuids = 0;
    uint32_t dropped = 0;
};

// Runs the (deterministic, GPU-free offline-mode) import of a source MODEL —
// the tinygltf::Model interchange every adapter (glTF/GLB, OBJ, USD) folds
// into — + writes every derived native asset + the manifest next to it (its
// directory). Identity is
// the LEDGER contract (see the identity block in asset_export.cpp): the
// family guid comes from the caller's explicit resolution (the .meta the
// pipeline resolved up front) or the previous manifest (identity carries
// across content edits — the digest records the change), falling back to the
// deterministic from-zero mint (SourceAssetGuid); SUBASSET guids carry from
// the previous manifest BY NAME (reordered re-exports keep every identity),
// unknown names mint deterministically, and an AMBIGUOUS name-group count
// change against a previous record FAILS (never a silent re-assignment).
// `prevIdentity` is the caller-resolved ledger (nullptr = look for a
// .gltf.meta beside the source — the editor/direct path; a manifest that
// exists but does not parse is a loud failure, never a silent re-mint).
// Returns false + err on a failed import, an identity failure or a failed
// write (a partial derivation leaves older files — the next successful
// derive overwrites them).
bool DeriveNativeAssets(const smvk::source::Scene& model,
                        const std::filesystem::path& gltfPath,
                        const std::string& gltfGuid,
                        const AssetManifest* prevIdentity,
                        const DeriveConfig& config,
                        AssetManifest& outManifest,
                        DeriveStats* outStats = nullptr,
                        std::string* err = nullptr,
                        // Non-glTF source dependencies the synthetic model cannot express
                        // (today: the .mtl files an OBJ source consumed — LoadModelFrom-
                        // SourceFile's extraDeps). Folded into the recorded sourceDigest so
                        // an .mtl edit re-derives exactly like a texture edit does.
                        const std::vector<std::string>& extraSourceDeps = {});

// THE MESH IMPORTER entry: parse + derive in one call. The parse is
// host-side (mesh source formats — .gltf/.glb through tinygltf, .obj
// through the tinyobjloader adapter, see LoadModelFromSourceFile — are
// import-time SOURCE formats, never runtime/VFS content; embedded
// textures extract to sidecar files at load). `gltfGuid` is the
// source's project identity — callers WITHOUT
// their own (assetdb-less, from-zero) pass "" and the derivation falls back
// to the previous manifest / the SOURCE FILE CONTENT (SourceAssetGuid);
// `prevIdentity` is the caller-resolved ledger (nullptr = the
// <source>.meta beside the source, when one exists). On success the
// .geometry + .material/.anim set + the manifest sit next to the
// source, and outManifest carries the table. The natural driver is
// MeshArtifactStale below (derive only when the artifacts are missing
// or the source changed).
bool ImportMeshSource(const std::filesystem::path& gltfPath,
                      const std::string& gltfGuid,
                      const AssetManifest* prevIdentity,
                      const DeriveConfig& config,
                      AssetManifest& outManifest,
                      DeriveStats* outStats = nullptr,
                      std::string* err = nullptr);

// ---- from-zero identity (register the original source, same uuid anywhere) --
// SourceAssetGuid: the glTF asset GUID derived DETERMINISTICALLY from the
// SOURCE FILE CONTENT (two-lane FNV-1a over the glTF bytes, 32-hex — the
// .meta GUID format). Identical bytes derive the identical GUID on any
// machine, in any directory, with no project DB and no .meta — a from-zero
// re-import reproduces the identity. DeriveNativeAssets falls back to this
// when neither the caller nor a previous manifest supplies the family
// identity (the FIRST import of a family); on every later import the
// identity CARRIES (the ledger), and this value only seeds the fresh mints.
// NOTE: this is the FROM-ZERO mint, not the live identity — logical
// identity is the ledger's (see DeriveNativeAssets), staleness is
// SourceContentDigest below (the full source set), so a texture/.bin edit
// re-derives without re-GUIDing the family.
[[nodiscard]] std::string SourceAssetGuid(const std::filesystem::path& gltfPath);
// SourceContentDigest: the STALENESS identity — the same two-lane hash
// over the source bytes PLUS every external source it pulls in (the
// .bin buffers + referenced images + extraSourceDeps, sorted by
// authored URI for determinism; missing/unreadable files contribute a
// ":missing:<uri>" marker, remote http(s) URIs contribute the URI
// alone). Same bytes anywhere = same digest; any edited dependency
// flips it. Recorded as sourcedigest= and compared by
// MeshArtifactStale: a texture, .bin or .mtl edit re-derives (the old
// single-file digest missed those — the source file itself never
// changes when a texture is repainted). GLB-EMBEDDED images extract to
// sidecar files at load (LoadModelFromSourceFile), so they enter the
// digest as ordinary external files — an all-embedded .glb whose
// extracted sidecars are untouched digests to its own bytes + the
// extracted payloads (deterministic; a hand-edit of an extracted
// sidecar flips it and the re-import regenerates it from the source).
[[nodiscard]] std::string SourceContentDigest(const std::filesystem::path& sourcePath,
                                              const smvk::source::Scene& scene,
                                              const std::vector<std::string>& extraSourceDeps = {});
std::string SourceContentDigest(const std::filesystem::path& gltfPath,
                                const tinygltf::Model& model,
                                const std::vector<std::string>& extraSourceDeps = {});
// Single-image import (import.exe + loose-image drops): writes
// <stem>.texture beside the source (editor CreateTextureAsset parity:
// sRGB/rgba8/full-chain/repeat/linear defaults; the guid is the source
// CONTENT digest, deterministic). Never overwrites an existing .texture
// (import settings live there — delete it to re-create); force=true
// recreates (settings reset). Returns false + err on IO failure.
bool ImportTextureSource(const std::filesystem::path& imagePath,
                         bool force,
                         std::string& outTexturePath,
                         std::string* err = nullptr);
// DerivedEntryGuid: the deterministic GUID of one derived entry keyed on
// (source guid, kind, source INDEX) — the legacy derivation shape (the
// pre-ledger manifests carry these; the two-lane hash over the seed).
[[nodiscard]] std::string DerivedEntryGuid(const std::string& sourceGuid,
                                           AssetKind kind,
                                           int sourceIndex);
// DerivedEntryGuidForName: the deterministic GUID of one derived entry
// keyed on the entry's LOGICAL KEY (source guid, kind, NAME, same-name
// occurrence ordinal) — the from-zero mint the ledger-aware derivation
// uses. A from-zero import reproduces the same GUID for the same NAMED
// asset regardless of how the DCC ordered the glTF arrays (unnamed assets
// have index-derived fallback names — no logical key exists to key on).
[[nodiscard]] std::string DerivedEntryGuidForName(const std::string& sourceGuid,
                                                  AssetKind kind,
                                                  const std::string& name,
                                                  int occurrence);

// The re-import gate: TRUE when the derived .geometry beside `gltfPath`
// is missing/empty, the manifest is missing/unparseable, the SOURCE SET
// changed (SourceContentDigest: the .gltf + .bin + referenced images — a
// repainted texture re-derives), or the recorded IMPORT FINGERPRINT
// does not match the caller's config (settings or implementation
// revision drift — changing the LOD ratios re-derives even on
// byte-identical sources). FALSE = the artifact set is current; open
// the .geometry directly without re-deriving. Digest-less (legacy)
// metas fall back to the mtime rule.
bool MeshArtifactStale(const std::filesystem::path& gltfPath,
                       const DeriveConfig& config = DeriveConfig{});

// The import pipeline revision: bump when the DERIVATION's observable
// behavior changes (what a re-import would produce differently —
// simplification rules, meshlet building, attribute stamping, format
// layout). Every recorded import fingerprint flips, so all artifacts
// re-derive once, deliberately.
inline constexpr uint32_t kImportPipelineRevision = 4;

// The import fingerprint: the settings + implementation-identity half of
// staleness (the CONTENT half is SourceContentDigest — identity and
// freshness are separate concepts). Hashes the derive gates, the LOD
// chain settings, the processor revision, and the fixed meshlet canon
// (64v/64t — a canon change re-derives every meshlet set). Same
// settings + same toolchain = same fingerprint, machine- and
// directory-independent.
[[nodiscard]] std::string ImportFingerprintFor(const DeriveConfig& config);

// The mesh source's EXTERNAL DEPENDENCY FILES (the .bin buffers +
// referenced images of a glTF/GLB — embedded images arrive here as
// their extracted sidecar files — plus the .mtl material libraries of
// an OBJ source; POSIX-relative authored URIs, remote http(s) URIs
// excluded — they are not copyable locals). The project import copies
// exactly this set + the source itself into the project. This module
// is the single source-aware surface (no second parser): the
// enumeration parses through the same LoadModelFromSourceFile path
// the importer uses.
[[nodiscard]] std::vector<std::string> GltfExternalDependencies(
    const std::filesystem::path& gltfPath);

// Readers (round-trip; the world build + the read-only inspector use them).
bool LoadMeshAsset(const std::filesystem::path& path, MeshAsset& out, std::string& err);
bool LoadMaterialAsset(const std::filesystem::path& path, MaterialAsset& out, std::string& err);
// Byte/text forms (VFS reads cook through the overlay; the host forms
// wrap these).
bool LoadMeshAssetBytes(const uint8_t* data, size_t size, MeshAsset& out, std::string& err);
bool LoadMaterialAssetText(const std::string& text, MaterialAsset& out, std::string& err);
bool SaveMaterialAsset(const std::filesystem::path& path,
                       const MaterialAsset& material,
                       std::string& err);
// Writer (round-trip; the COOK writes cooked artifacts back: stamped
// chart UVs ride the shading blobs verbatim, meshlets/LODs persist,
// and the v2 trailing registry carries the per-blob lightmap binding).
// Returns false with err set on IO failure.
bool SaveMeshAsset(const std::filesystem::path& path, const MeshAsset& m, std::string& err);
// Reads <gltfPath>.meta (the manifest of an already-imported glTF).
bool LoadAssetManifest(const std::filesystem::path& gltfPath, AssetManifest& out, std::string& err);
// Text form (VFS reads cook through the overlay; the host form wraps
// this). Tolerant: unknown keys skip, a missing guid fails.
bool LoadAssetManifestText(const std::string& text, AssetManifest& out, std::string& err);
// Writes the manifest (DeriveNativeAssets' tail; exposed for tests).
bool SaveAssetManifest(const std::filesystem::path& gltfPath,
                       const AssetManifest& manifest,
                       std::string& err);

// ---- shared material-asset import (editor + cook) -------------------------
// The SINGLE import path for asset-browser materials (a .material + its
// texture files beside it — see EditorApp::AssignMaterialAsset, which this
// mirrors): parses the asset, loads its texture sources (KTX2 passthrough,
// other sources transcoded to KTX2 honoring the TexRef srgb flag), creates
// the cluster material + registers "asset://<guid>" and the texture URIs
// (URI = the POSIX file path). The ORIGINAL texture source bytes ride the
// cluster pool entries (cooks re-embed from source).
//
// ctx != nullptr (editor): the textures also GPU-load through it so the
// live view shows them this frame (the caller refreshes its pool->RHI map
// afterwards — editor-side state). ctx == nullptr (cook): pool + URI +
// source registration only; no GPU work.
// Returns the cluster material handle (empty + err on failure).
tour::WorldPageMaterialHandle ImportMaterialAssetToCluster(tour::WorldPage& cluster,
                                                           const std::filesystem::path& assetPath,
                                                           smvk::ResourceManager* ctx,
                                                           std::string& err);
// The editor's deterministic default-material seed ("editor://default"):
// reuses the registered handle when one exists, else creates it (metallic
// 0, roughness 0.9). The editor wraps this with its world materialLocations
// bookkeeping; cooks call it directly when a tour carries the seed record.
tour::WorldPageMaterialHandle EnsureClusterDefaultMaterial(tour::WorldPage& cluster);
// The BUILT-IN solid-pink error texture asset ("editor://error_texture"):
// reuses the registered handle when one exists, else mints it from the
// standalone pink KTX2 (64x64 sRGB RGBA8 — see ktx_error_texture.h).
// Texture slots that FAIL to load (missing/empty/undecodable source,
// failed conversion) bind this instead of empty, so a broken texture
// reads as an unmistakable pink surface — reported, never invisible and
// never fatal. Cook mode mints the pool id + stash only (the cook
// embeds the pink payload; the runtime streams it like any texture).
smvk::TextureHandle EnsureClusterErrorTexture(tour::WorldPage& cluster, smvk::ResourceManager* ctx);

// ---- shared texture-asset import (editor + cook) --------------------------
// The SINGLE import path for .texture assets (a .texture + its source image
// beside it, see TextureAsset): parses the asset, reads the source (KTX2
// passthrough — the header pre-decided colorspace/format/mips; LDR sources
// converted honoring the asset's import settings), registers the cluster
// texture + its sampler (filter/wrap) and stashes the GPU-READY payload
// bytes (the conversion is baked at import; the cook passthrough-embeds them
// — RGBA8/BCn payloads never need a cook-time transcode). URI = the POSIX
// .texture file path (re-imports dedupe through it). Materials reference
// .texture files through their tex refs — ImportMaterialAssetToCluster
// routes those here.
//
// ctx != nullptr (editor): the texture also GPU-loads through it (the caller
// refreshes its pool->RHI map afterwards). ctx == nullptr (cook): pool +
// URI + source registration only; no GPU work.
// Returns the cluster texture handle (empty + err on failure).
//
// force (the LIVE-REFRESH lane, the watched-project texture leg):
// re-import over a STANDING uri — the default URI-dedupe returns the
// existing handle and never re-reads the source; force re-transcodes
// the (edited) source, lands a FRESH pool entry + handle, upserts the
// uri/sampler/stash onto it and DESTROYS the replaced pool row (the
// old RHI Holder releases through the deferred queue — in-flight
// frames sampling the old image finish first; the retire-margin
// discipline). `replacedHandle` (optional out) carries the OLD handle
// so the caller can rewire its material slots (they store GLOBAL RHI
// pool indices — the caller owns the cross-cluster rewrite + its
// pool->bindless map rebuild). Default false keeps the dedupe
// contract everywhere else.
smvk::TextureHandle ImportTextureAssetToCluster(tour::WorldPage& cluster,
                                                const std::filesystem::path& assetPath,
                                                smvk::ResourceManager* ctx,
                                                std::string& err,
                                                bool force = false,
                                                smvk::TextureHandle* replacedHandle = nullptr,
                                                const std::string& assetUri = {});

} // namespace smvk::assets
