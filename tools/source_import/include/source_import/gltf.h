// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <source_import/cutout_mips.h>
#include <source_import/source_scene.h>
#include <tiny_gltf.h>

// ---------------------------------------------------------------------------
// Artifact-cache hook (optional): the registry store adapter the
// editor and PakCooker inject. Consulted BEFORE a texture transcode,
// fed AFTER — a hit serves exactly the payload a fresh transcode of
// the same source would produce; a miss (or no hook at all) simply
// transcodes. The cache NEVER gates correctness: .tour -> pak cooks
// succeed regardless of cache state.
// ---------------------------------------------------------------------------
struct SourceArtifactCache {
    virtual ~SourceArtifactCache() = default;
    // klass: "texture" today. sourceHash: TextureConversionHash().
    // False = miss (transcode proceeds).
    virtual bool Get(const std::string& klass,
                     const std::string& uri,
                     std::vector<uint8_t>& out) = 0;
    // Stage the cooked payload (the owner Flushes after the import
    // batch; a failed Put never blocks — the payload is used anyway).
    virtual bool Put(const std::string& klass,
                     const std::string& uri,
                     const void* payload,
                     size_t payloadSize,
                     const std::string& sourceHash,
                     const std::string& meta) = 0;
    // Registry-only hash probe (the "is this cached entry CURRENT?"
    // gate). Default true = callers without registry access accept
    // any Get hit (legacy behavior); real adapters override with the
    // actual lookup. A Has-miss before Get prevents serving STALE
    // bytes (a different source under the same uri).
    virtual bool Has(const std::string& klass,
                     const std::string& uri,
                     const std::string& sourceHash) {
        (void)klass;
        (void)uri;
        (void)sourceHash;
        return true;
    }
};

// Asset-GUID resolver hook (optional): the editor injects its project
// asset directory so tour `reference -guid <hex>` lines resolve
// identity-first (the GUID tracks the source file across moves/
// renames through its .meta sidecar; the recorded -source path stays
// as the fallback). Null (cooker, baker, tests) keeps path-only
// resolution — GUIDs stored in tours are simply unused there.
struct SourceGuidResolver {
    virtual ~SourceGuidResolver() = default;
    // "" when unknown/invalid — the caller falls back to -source.
    virtual std::string PathForGuid(const std::string& guid) = 0;
};

// ---------------------------------------------------------------------------
// IMPORT INPUT PLUGS (serialized in the SOURCE asset's .meta sidecar —
// never the tour format; the tour already references source assets by
// GUID, and a plug is per-asset input data, so it travels with the asset).
//
// Texture relink plug ("plug.texture.N.old/new" rows in <source>.meta):
// when an image's authored uri matches `oldUri` (EXACT match; the relink
// author picks the exact row), the importer reads `newPath` INSTEAD —
// applied identically by the editor (live import), PakCooker (cook) and
// GiBaker (bake), so a relink is viewport-, cook- and bake-safe. The
// registered asset identity stays the ORIGINAL image's (the import stays
// addressable at its authored uri; the plug is a pure input).
// ---------------------------------------------------------------------------
struct SourceTextureRemap {
    std::string oldUri;  // authored glTF image uri (the plug key)
    std::string newPath; // replacement source (host path; VFS-relative ok)
};

// One imported image, per source ("importer data" — what the import saw,
// reported to the caller so post-import tools (the editor's path panel +
// live relink) never need the parsed glTF):
struct SourceImportImage {
    std::string source;   // resolved source file this image belongs to
    std::string uri;      // authored glTF image uri
    std::string identity; // registered asset identity ("" = failed)
    bool loaded = false;  // bytes resolved + registered
    struct User {
        std::string materialUri; // "<source>#mat.N" (resolves per cluster)
        const char* slot = "";   // "baseColorTex", ...
    };
    std::vector<User> users; // (material, slot) pairs that sample it
};

// Texture-relink plugs of one source asset (its <source>.meta sidecar).
// Missing sidecar / no plug rows = empty (the common case). The .meta
// format is owned by artifact_cache (assetdb.h); this is the tolerant
// read side shared by every importer entry point.
std::vector<SourceTextureRemap> ReadTextureRemapPlugs(const std::string& resolvedSourcePath);

// Deterministic texture-conversion cache key: FNV-1a 64 over the
// SOURCE bytes with the transfer (srgb/linear) mixed in. The ONLY
// producer and consumer of these keys is source_import (the store
// treats them as opaque strings), so identical inputs always map to
// the same artifact across editor sessions and cooks.
std::string TextureConversionHash(const void* data, size_t size, bool srgb);

#include <Engine/App/world_page.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/meshlet.h>
#include <Engine/Asset/tour.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Vfs/vfs.h>

#include <source_import/asset_export.h>

#include <functional>
#include <map>

namespace tour {
class TextureStreamer;
}

struct SourceSceneImporter {
    SourceSceneImporter(tour::WorldPage& inCluster,
                        const smvk::source::Scene& inScene,
                        std::filesystem::path inGltfModelPath);
    void setTextureStreamer(tour::TextureStreamer* streamer) {
        textureStreamer_ = streamer;
    }
    void import(int gltfNodeIndex) {
        importNodeRecursive(gltfNodeIndex, 0, 1, true);
    }
    // Attach this glTF node's subtree UNDER an existing cluster scene
    // node (nested scene references: the placeholder group node created
    // by ApplySceneReferences). Same recursion as import().
    // TOP-OF-CHAIN BASIS: every import entry (import/importUnder — each
    // independent glTF chain) applies the coordFix basis ONCE at its
    // first node (C * M_top): node locals stay RAW (identity nodes stay
    // identity — the authoring frame is honest), vertices/AABBs/
    // normals/tangents stay raw, and every node's world basis is
    // C * gltfWorld (the render lands exactly where the old per-node
    // conjugation put it).
    void importUnder(int gltfNodeIndex, int parentSceneNode, int level) {
        importNodeRecursive(gltfNodeIndex, parentSceneNode, level, true);
    }
    // Multicore texture read + upload: decodes/transcodes all KTX2 files
    // referenced by the scene's materials on worker threads and uploads
    // them in parallel. Fills textureCache so per-material creation hits
    // the cache. Safe to call once before importing nodes; missing entries
    // still fall back to sequential load in getOrCreateMaterial.
    void preloadTextures();
    // Cook/render configuration. All reads go through the texture source
    // (host files by default, or a VFS overlay for the cooker); every
    // created asset is stamped with its VFS-path asset URI (see
    // Asset/asset_registry.h) so paks round-trip the lookup maps.
    // The texture source resolves a glTF-relative image uri (posix) to
    // decoded source bytes plus the VFS identity path for that texture.
    struct TextureSource {
        virtual ~TextureSource() = default;
        virtual std::optional<std::vector<uint8_t>> ReadBytes(const std::string& imageUri) = 0;
        virtual std::string ResolveIdentity(const std::string& imageUri) const = 0;
        // Host filesystem path backing imageUri when the source is
        // host-backed (sidecar cache placement); nullopt for VFS sources.
        virtual std::optional<std::filesystem::path> HostPath(const std::string& imageUri) const {
            (void)imageUri;
            return std::nullopt;
        }
    };
    void setTextureSource(std::shared_ptr<TextureSource> source);
    void setModelUriBase(const std::string& vfsPath);
    // Optional artifact-cache hook (see SourceArtifactCache above):
    // consulted before texture transcodes. Not owned; outlives the
    // importer call scope (owner flushes staged puts afterwards).
    void setArtifactCache(SourceArtifactCache* cache) {
        artifactCache_ = cache;
    }
    void setMeshOptConfig(const smvk::MeshOptConfig& config);
    // Meshlet cook config (disabled by default). When enabled,
    // getOrCreateMesh builds meshlets from the optimized upload and stamps
    // them on the WorldPage keyed by mesh URI.
    void setMeshletConfig(const smvk::MeshletConfig& config);
    // Far-shading derivation (DeriveConfig::shaderLods parity; DEFAULT
    // OFF). When enabled, getOrCreateMaterial derives
    // MaterialCreateInfo::allowFarVertexLit for opaque materials (the
    // cheap vertex-lit program has no cutout/blend, so masked/blend stay
    // lit regardless). Off = fresh imports carry the ShaderLodPolicy
    // default (vertex-lit off); explicit tour/material authoring
    // (farVertexLit) always wins.
    void setDeriveShaderLods(bool enabled) {
        deriveShaderLods_ = enabled;
    }
    // Cooked file nodes (tour fileNode records / editor image defs):
    // per-texture colorspace + sampler intent for KTX conversion, matched
    // to glTF images by path basename then stem. Empty = usage inference
    // only (baseColor/emissive = sRGB, everything else linear).
    void setFileNodes(const std::vector<tour::FileNode>& nodes);
    // KTX auto-convert (default on): non-KTX sources transcode in-process
    // (stb decode + libktx write, `.ktx2` sidecar cached next to the
    // source). Off restores warn-and-skip for non-KTX payloads.
    void setAutoKtx(bool enabled) {
        autoKtx_ = enabled;
    }
    void setCoordFix(int mode) {
        coordFix_ = mode;
    }
    void setPreTransform(const glm::mat4& m) {
        preTransform_ = m;
    }
    // Texture-relink input plugs (see SourceTextureRemap): consulted BEFORE
    // the texture source read in both load paths (sequential + preload).
    // The import registers the ORIGINAL image identity; the plug only
    // redirects the bytes.
    void setTextureRemaps(const std::vector<SourceTextureRemap>* remaps) {
        textureRemaps_ = remaps;
    }
    // Importer data out-collector (see SourceImportImage): one row per
    // referenced image (loaded or failed), with the (material, slot) users.
    // The collector OWNS the rows; the importer appends. Null = no record.
    void setImportImages(std::vector<SourceImportImage>* out) {
        importImages_ = out;
    }
    // Multiplies the scene root's local transform by preTransform_ (left).
    void applyPreTransform(::tour::TransformHierarchy& scene, int rootNode);
    // glTF node index -> cluster scene node id (filled by the import
    // traversal; -1 = not imported). The ASSET DERIVATION uses it to
    // retarget glTF animation targets + material bindings onto the
    // deterministic cluster ids (the same order the .mesh asset stores).
    const std::vector<int>& gltfNodeMap() const {
        return gltfNodeMap_;
    }
    // SKIN post pass (the Northlight data path): builds the cluster
    // Skeleton from the glTF skins (joints via the fully-populated node
    // map + inverseBindMatrices) and patches every recorded
    // (mesh, skin) pair's retained upload with the packed PackedSkinInfluences
    // stream (JOINTS_0/WEIGHTS_0 -> top-4 normalized RGBA8). Called by
    // the import flow's owner AFTER the node walk finishes (the joint
    // nodes may import after the meshes that reference them). The
    // stream rides the retained uploads through the serializer; the
    // cluster's skeleton lands in the scene blob's trailing section.
    // Returns the number of skinned meshes patched.
    int BuildSkinData();

    // STRICT OVERFLOW: true once the bounded static-mesh pool filled during
    // upload (getOrCreateMesh sets it on an empty upload handle). The derive
    // owner must fail loudly on this instead of serializing a truncated
    // cluster — and partition the content into bounded clusters.
    bool MeshOverflow() const {
        return meshOverflow_;
    }
    size_t MeshOverflowCount() const {
        return meshOverflowCount_;
    }

  private:
    tour::WorldPageMaterialHandle getOrCreateMaterial(int gltfMaterialIndex);

    // A fully-derived, upload-ready mesh payload (PHASE A — the pure,
    // CPU-bound meshopt/meshlet/LOD derivation). prepareMeshes computes one
    // per (mesh, primitive) in PARALLEL (one task per mesh) before the node
    // walk; getOrCreateMesh then only uploads + registers it (PHASE B — the
    // cluster mutation, sequential on the traversal thread).
    struct DerivedMesh {
        tour::MeshData data;         // optimized upload (copied into the cluster)
        smvk::LodInfo lod;           // LOD0 metadata (groupId/triCount/acmr)
        smvk::CookedMeshlets cooked; // baked meshlets (empty when none)
        bool haveMeshlets = false;
        bool canopy = false;                   // static vegetation with vertex tags
        std::vector<smvk::CookedLod> lodChain; // LOD siblings (empty when none)
    };

    // Phase A pre-pass: resolves the skinned + large-placed flags (a single
    // O(nodes) walk — the old per-mesh traversal was O(meshes x nodes)), then
    // derives every mesh's optimized upload + meshlets + LOD chain in parallel
    // into meshDerived_. Runs ONCE (idempotent guard) on the first
    // getOrCreateMesh; the configs (meshOptConfig/meshletConfig/coordFix_)
    // must be set first (they are, before any import()).
    void prepareMeshes();
    // Phase A2 (the batch upload): runs ONCE after prepareMeshes, uploads
    // EVERY derived base + LOD-sibling mesh in ONE WorldPage::UploadMeshes call
    // (the GPU bulk-copy path, or the offline per-mesh loop), then registers
    // their URIs/LODs/meshlets and releases the derived payloads. getOrCreateMesh
    // becomes a pure cache lookup after this. Keeps the lazy semantics (nothing
    // uploads until the first mesh is referenced) but replaces the per-mesh
    // WorldPage::UploadMesh with the batch API.
    void uploadPreparedMeshes();
    // Derives ONE mesh's upload-ready payload. Pure over `model` + the configs
    // (never touches the cluster), so it runs safely on a worker thread.
    // `skinned` attaches the primitive's JOINTS_0/WEIGHTS_0 as a
    // PackedSkinInfluences stream BEFORE the meshopt pass, so it rides the
    // vertex remap in lockstep with the geometry (BuildSkinData then only
    // builds the Skeleton + publishes the stream; a stream attached after
    // optimization would desync from the reordered vertices and spike).
    // `largePlaced` is the LOD gate resolved by prepareMeshes' node walk.
    DerivedMesh deriveMesh(int gltfMeshIndex,
                           int primitiveIndex,
                           bool skinned,
                           bool largePlaced) const;
    // Phase B: upload + register a pre-derived mesh (see prepareMeshes).
    tour::WorldPageStaticMeshHandle getOrCreateMesh(int gltfMeshIndex, int primitiveIndex);

    tour::WorldPageLightHandle getOrCreateLight(int gltfLightIndex, bool staticLight);
    // Importer data rows (see setImportImages): find-or-create the row for
    // imageIndex (nullptr when no collector), note the import result, and
    // append the (material, slot) users as getOrCreateMaterial walks slots.
    SourceImportImage* importImageRow(int imageIndex);
    void noteImage(int imageIndex, const std::string& identity, bool loaded);
    void noteImageUser(int imageIndex, const std::string& materialUri, const char* slot);
    void importNodeRecursive(int gltfNodeIndex,
                             int parentSceneNode,
                             int level,
                             bool topOfImport = false // the chain's first node carries the
                                                      // coordFix basis (see importUnder)
    );
    tour::WorldPage& cluster;
    const smvk::source::Scene& sourceScene_;
    std::filesystem::path gltfModelPath;
    std::shared_ptr<TextureSource> textureSource;
    std::string modelUriBase;            // normalized VFS file part for asset URIs
    smvk::MeshOptConfig meshOptConfig{}; // disabled by default (runtime parity)
    smvk::MeshletConfig meshletConfig{}; // disabled by default (opt-in cook)
    bool deriveShaderLods_ = false; // setDeriveShaderLods (far-shading derivation, default off)
    bool autoKtx_ = true;
    std::vector<tour::FileNode> fileNodes_;
    int coordFix_ = 0; // 0=engine fix, 1=skip, 2=invert Y, 3=cancel root -90°X + 100x scale
    std::vector<int> gltfNodeMap_; // glTF node idx -> cluster node id (-1 = none)
    glm::mat4 preTransform_{1.0f};
    std::vector<tour::WorldPageMaterialHandle> materialCache;
    std::vector<std::vector<tour::WorldPageStaticMeshHandle>> meshCache;
    // Phase A derived payloads (see DerivedMesh): [mesh][prim], filled by
    // prepareMeshes before the node walk uploads anything.
    std::vector<std::vector<DerivedMesh>> meshDerived_;
    bool meshesPrepared_ = false;
    bool meshesUploaded_ = false; // uploadPreparedMeshes ran (batch upload done)
    // STRICT OVERFLOW: set when the bounded static-mesh pool fills during
    // upload. The derive must treat this as a hard failure (fail the import,
    // never silently drop geometry) and partition the content into bounded
    // clusters instead.
    bool meshOverflow_ = false;
    size_t meshOverflowCount_ = 0;
    std::vector<tour::WorldPageLightHandle> lightCache;        // gltf light index -> handle
    std::unordered_map<int, smvk::TextureHandle> textureCache; // imageIndex -> handle
    // glTF skin references recorded during the node walk: (mesh handle,
    // glTF skin index, glTF mesh index, primitive index) per primitive
    // of a node carrying node.skin. BuildSkinData consumes them.
    struct SkinRef {
        tour::WorldPageStaticMeshHandle mesh;
        int skinIndex = -1;
        int gltfMeshIndex = -1;
        int primitiveIndex = -1;
    };
    std::vector<SkinRef> skinRefs_;
    // Optional texture-streaming sink: when set (and not cooking), uploads
    // go through TextureStreamer::StreamTexture (tail-resident) instead of
    // the full-res LoadKtxTexture* path. Owned by the caller (app/world).
    tour::TextureStreamer* textureStreamer_ = nullptr;
    // Optional artifact cache (registry store adapter): texture
    // transcode acceleration. Not owned.
    SourceArtifactCache* artifactCache_ = nullptr;

    // Texture-relink input plugs (not owned; see setTextureRemaps).
    const std::vector<SourceTextureRemap>* textureRemaps_ = nullptr;
    // Importer data out-collector (not owned; see setImportImages) +
    // the imageIndex -> row index so noteImage/noteImageUser find rows.
    std::vector<SourceImportImage>* importImages_ = nullptr;
    std::unordered_map<int, size_t> importImageRows_;

    smvk::TextureHandle loadTextureForImage(int imageIndex, int textureIndex);
    // KTX auto-convert: file-node match for an image URI (basename, then
    // stem; null when no file node covers it).
    const tour::FileNode* matchFileNode(const std::string& imageUri) const;
    // Usage inference: true when any material samples the image as
    // baseColor/emissive (sRGB); data maps (normal/metallic/roughness/
    // occlusion) and unknown uses are linear.
    bool inferSrgb(int imageIndex) const;
    // KTX2 bytes for a source payload: KTX2 passes through; anything
    // else promotes a fresh `.ktx2` sidecar or transcodes (+caches the
    // sidecar when host-backed). False + err = keep today's skip.
    bool resolveKtxBytes(const std::string& imageUri,
                         std::vector<uint8_t> srcBytes,
                         int imageIndex,
                         std::vector<uint8_t>& out,
                         std::string& err) const;
    tour::WorldPageMaterialHandle defaultMaterialHandle{};
};

// THE source-model loader (every mesh import funnels through here):
// dispatches by format — glTF (ASCII JSON) and GLB (detected by MAGIC,
// never by extension) load through tinygltf, .obj through the
// tinyobjloader adapter (LoadObjFileAsModel below) — then EXTRACTS
// every embedded image (data: URIs, GLB bufferView payloads) to a
// sidecar file beside the source and rewrites its uri, so the whole
// downstream (texture sources, .material TexRefs, project dependency
// staging, the content digest) addresses embedded textures exactly
// like authored external files. A failed extraction (read-only source
// directory) fails the load LOUDLY — every consumer needs the file.
// `extraDeps` (optional out) receives source dependencies the synthetic
// model cannot express: today the .mtl files an OBJ source consumed.
// Native OpenUSD stage adapter; compiled only when TOURMALINE_WITH_USD=ON and
// into a SEPARATE USD-only static library (usd_import) linked just by the
// Import tool and the USD tests — the runtime and cookers never link it, so
// they stay USD-agnostic (no USD link, no USD runtime DLLs).
// LoadModelFromSourceFile dispatches .usd through the UsdFileAsModel pointer
// below; a null pointer reports the honest "USD import disabled" error. The
// output is the SAME in-memory interchange as the OBJ adapter: the existing
// artifact derivation owns all asset serialization and packaging.
bool LoadUsdFileAsModel(tinygltf::Model& model,
                        const std::filesystem::path& path,
                        std::vector<std::string>& dependencies);
// The dispatch pointer (defined null in gltf.cpp; set by usd_import.cpp's
// static registrar when the USD library is linked).
extern bool (*UsdFileAsModel)(tinygltf::Model&,
                              const std::filesystem::path&,
                              std::vector<std::string>&);

// The baked placement asset (PointInstancer vegetation) the last successful
// .usd import produced, or null when the adapter is not linked / no instancer
// was present. Defined only in usd_import.cpp (the USD-only library).
namespace tour {
struct BakedPlacementAsset;
}
// The baked-placement accessors (the USD PointInstancer expansion), NULL when
// the USD adapter is not linked (usd_import's static registrar sets them — the
// same indirection as the UsdFileAsModel dispatch pointer).
extern const tour::BakedPlacementAsset* (*LastImportedBakedPlacement)();
extern tour::BakedPlacementAsset* (*MutableLastImportedBakedPlacement)();

// Source adapter boundary: tinygltf types never reach native asset derivation.
bool DecodeGltfSourceScene(const tinygltf::Model& input,
                           smvk::source::Scene& output,
                           std::string* error = nullptr);

bool LoadModelFromSourceFile(tinygltf::Model& model,
                             const char* filename,
                             std::vector<std::string>* extraDeps = nullptr);

// The OBJ adapter (obj_import.cpp): parses the .obj (+ its mtllib
// .mtl files, which must exist — a missing material library is a loud
// failure, matching the "missing dependency" policy of the glTF lane)
// and builds the tinygltf::Model interchange form in memory: one
// glTF node per OBJ shape (names preserved), one mesh per shape with
// the faces grouped into primitives by material, PBR fields mapped
// from the MTL dialect (Kd/map_Kd -> baseColor, Ke/map_Ke -> emissive,
// `norm` -> normalTexture, the PBR extension scalars when authored,
// roughness from Ns otherwise; map_bump is deliberately NOT bound — a
// height field is not a normal map) and map paths normalized to POSIX
// uris relative to the .obj. OBJ and glTF share the Y-up right-handed
// basis, so no correction transform is applied. `mtlDeps` receives the
// .mtl file names as authored (the digest/staging dependency set).
bool LoadObjFileAsModel(tinygltf::Model& model,
                        const std::filesystem::path& objPath,
                        std::vector<std::string>& mtlDeps);

// glTF punctual aim axis (KHR_lights_punctual: the light node's -Z
// direction). Raw locals (the coordFix basis rides the chain top):
// resolve world aims as globalTransform * (0,0,-1) in every mode.
// glTF punctual lights aim along their node's -Z axis. Raw locals
// (the basis rides the chain top): the world aim reads straight off
// the node's global transform - globalTransform * (0,0,-1) - in
// every coordFix mode. (The old per-node conjugation needed the
// coordFix-0 special case +Z read; the chain-top basis kills it.)
// INLINE BY DESIGN: the ENGINE's WorldRenderer consumes this too, and
// an out-of-line definition in source_import made libengine carry an
// unresolved source_import symbol - every host then had to link
// source_import AFTER engine (MSVC tolerates any order; GNU ld scans
// archives once and the apphost-mediated order emitted source_import
// first -> undefined reference). Header-defined = no link dependency,
// the layering debt dies here.
inline glm::vec3 GltfPunctualAimAxis(int) {
    return glm::vec3(0.0f, 0.0f, -1.0f);
}

// The node's RAW local as authored (matrix verbatim, else T*R*S from
// the TRS fields). The coordFix basis NEVER lands here - it rides the
// imported chain top's local instead (see importUnder). The anim
// exporter derives the per-node conjugation basis from this (see
// asset_export.cpp's .anim writer).
glm::mat4 GetNodeLocalTransform(const tinygltf::Node& n);

// Host-file texture source (default importer behavior): reads
// baseDir/imageUri from the host filesystem; identity is the normalized
// host-relative path so asset URIs match the VFS layout 1:1.
struct HostTextureSource final : SourceSceneImporter::TextureSource {
    explicit HostTextureSource(std::filesystem::path baseDir);
    std::optional<std::vector<uint8_t>> ReadBytes(const std::string& imageUri) override;
    std::string ResolveIdentity(const std::string& imageUri) const override;
    std::optional<std::filesystem::path> HostPath(const std::string& imageUri) const override;

  private:
    std::filesystem::path baseDir_;
};

// In-process texture conversion (tex_transcode.cpp): stb-decodes LDR
// sources (PNG/JPG/TGA/BMP/...) and writes a KTX2 (full or clamped mip
// chain, gamma-correct for sRGB) via libktx, attempting zstd
// supercompression. The encode format picks the payload: Rgba8
// (uncompressed — the default) or a block-compressed target (BCn,
// encoded in-process through DirectXTex's block codecs; the sRGB flag
// picks the sRGB VkFormat variant — same block bytes, a view
// interpretation). maxMipLevels > 0 clamps the generated chain to the
// top N levels. False + err when the source isn't decodable (HDR
// .hdr/.exr must be checked by the caller — stb would mangle them).
enum class KtxEncodeFormat : int {
    Rgba8 = 0, // uncompressed RGBA8 (the import default)
    Bc1 = 1,   // BC1 RGB (+1-bit alpha) — opaque color
    Bc3 = 2,   // BC3 RGBA — alpha color
    Bc4 = 3,   // BC4 R — single-channel data
    Bc5 = 4,   // BC5 RG — two-channel data (normal XY)
    Bc7 = 5,   // BC7 RGBA — high-quality alpha color
};
// "rgba8"|"bc1"|"bc3"|"bc4"|"bc5"|"bc7" (round-trip; false on unknown).
const char* KtxEncodeFormatName(KtxEncodeFormat f);
bool KtxEncodeFormatFromName(const std::string& name, KtxEncodeFormat& f);
// Vulkan VkFormat for a target + transfer (core values, stable —
// hardcoded like the R8G8B8A8 constants below, no Vulkan header
// dependency).
uint32_t KtxEncodeFormatVkFormat(KtxEncodeFormat f, bool srgb);
// True for the block-compressed targets (Rgba8 is not).
inline bool KtxEncodeFormatIsBcn(KtxEncodeFormat f) {
    return f != KtxEncodeFormat::Rgba8;
}
bool TranscodeImageToKtx2(const uint8_t* srcBytes,
                          size_t srcSize,
                          bool srgb,
                          const std::string& logName,
                          std::vector<uint8_t>& outKtx2,
                          std::string& err,
                          KtxEncodeFormat format = KtxEncodeFormat::Rgba8,
                          uint32_t maxMipLevels = 0,
                          const tour::CutoutMipSettings* cutout = nullptr);

namespace tour {
// Generated atlases can pass the same RGBA8 bytes they use for their PNG
// preview. Takes ownership of mip zero and builds the lower levels once.
bool EncodeRgbaToKtx2(std::vector<uint8_t> rgba,
                      uint32_t width,
                      uint32_t height,
                      bool srgb,
                      const std::string& logName,
                      std::vector<uint8_t>& outKtx2,
                      std::string& err,
                      KtxEncodeFormat format,
                      uint32_t maxMipLevels,
                      const CutoutMipSettings* cutout);
} // namespace tour

// Source-header probe (tex_transcode.cpp; read-only texture-asset
// inspector fields): a KTX2 source reports its header-decided facts
// (dims, chain depth, VkFormat, transfer, Basis-family payload); an
// LDR source (PNG/JPG/TGA/BMP/...) reports its dims + components only
// (the import settings decide everything else). False on undecodable
// bytes (the caller reports it).
struct TextureSourceInfo {
    bool isKtx2 = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t components = 0; // LDR only (stb report)
    uint32_t mipLevels = 0;  // KTX2 only (the file's chain)
    uint32_t vkFormat = 0;   // KTX2 only
    bool srgb = false;       // KTX2 transfer (LDR: the import setting)
    bool bcn = false;        // KTX2 payload is block-compressed
    bool basis = false;      // KTX2 payload needs a (cook-time) transcode
};
bool ProbeTextureSource(const uint8_t* data, size_t size, TextureSourceInfo& out);

// VFS texture source (cooker path): reads through an OverlayVfs mounted
// with the content tree; identity is the VFS path itself.
struct VfsTextureSource final : SourceSceneImporter::TextureSource {
    VfsTextureSource(const smvk::OverlayVfs* vfs, std::string vfsBaseDir);
    std::optional<std::vector<uint8_t>> ReadBytes(const std::string& imageUri) override;
    std::string ResolveIdentity(const std::string& imageUri) const override;

  private:
    const smvk::OverlayVfs* vfs_ = nullptr;
    std::string vfsBaseDir_;
};

// ---------------------------------------------------------------------------
// THE MESH ARTIFACT BUILD (the .geometry preprocessed asset — see
// asset_export.h, the MeshImporter): builds the referenced subtree from
// the DERIVED blobs with NO glTF re-parse, no tinygltf, no re-import.
// Node ids are IDENTICAL to the source import (the derivation copied
// them), so nested .tour replays, overrides and cooks address the same
// nodes. Materials bind through their .material assets (GUID ->
// manifest file -> values + textures, loaded/transcoded through
// textureSource); meshlets + LOD chains ride the trailing registry
// section. Cook mode works (AoS uploads, cook texture ids); the runtime
// streams/uploads through `streamer` when set.
// `ph` anchors the subtree: the cluster scene node the artifact's node 0
// (its import root) grafts under (0 = the scene root — the plain
// artifact-session shape; ApplySceneReferences passes its placeholder).
// `readSibling` reads the .material files beside the .geometry (host or
// vfs — the caller's resolution). Returns the node count built
// (0 = failure; the caller reports, never falls back).
// ---------------------------------------------------------------------------
// Per-source build reuse. The geometry uploads + URI/meshlet/LOD registry +
// materials are GLOBAL to a cluster (one per UNIQUE resolved source); only
// the node hierarchy + instance bindings differ per reference. An instanced
// scene (N `source` lines naming one .geometry) reuses the first build's
// uploads instead of re-uploading the geometry N times — turning the cook
// from O(N * full-geometry-build) into O(N * node-instantiation).
struct BuiltMeshCacheEntry {
    std::vector<tour::WorldPageStaticMeshHandle> handles; // base + LOD, upload order
    std::unordered_map<std::string, tour::WorldPageMaterialHandle> matOf; // guid -> material
};

size_t BuildFromMeshAsset(
    tour::WorldPage& cluster,
    tour::TextureStreamer* streamer,
    const smvk::assets::MeshAsset& asset,
    const smvk::assets::AssetManifest& manifest,
    const std::string& meshBaseUri,
    int ph,
    const std::shared_ptr<SourceSceneImporter::TextureSource>& textureSource,
    bool autoKtx,
    SourceArtifactCache* artifactCache,
    const std::function<std::optional<std::vector<uint8_t>>(const std::string&)>& readSibling,
    std::map<std::string, BuiltMeshCacheEntry>* reuseCache = nullptr,
    const std::string& cacheKey = std::string());

// ---------------------------------------------------------------------------
// Clarisse-style nested SCENE REFERENCES.
//
// `reference` lines in a .tour describe placeholder nodes whose subtree is
// ANOTHER scene, kept as a reference (structure + link to the source, never
// a flattened duplicate). This loader inlines them into the cluster scene:
//   - one placeholder group node per reference, under the recorded parent
//     (cluster node id), named "REF <name>" (deterministic ids: the import
//     stays reproducible, so tour commands and overrides addressing the
//     referenced nodes keep working);
//   - the referenced source's glTF imported beneath the placeholder;
//   - NESTING: each referenced source's own .tour (<stem>.tour next to it)
//     can carry its own `reference` lines — resolved recursively, so
//     shot -> car -> wheel chains assemble in one pass. Cycle-guarded
//     (a source never references itself up its own chain) + depth-capped.
//
// Host filesystem when vfs == nullptr (editor); VFS-resolved when set
// (cooker). outPlaceholderNodes receives the created placeholder CLUSTER
// node ids in doc.references order (level-1 refs only). Returns the
// number of references applied (level-1 + nested).
// ---------------------------------------------------------------------------
size_t ApplySceneReferences(tour::WorldPage& cluster,
                            const tour::Doc& doc,
                            const std::string& ownerBaseDir,
                            smvk::ResourceManager* ctx,
                            tour::TextureStreamer* streamer,
                            const smvk::OverlayVfs* vfs,
                            const smvk::MeshOptConfig& meshOpt = smvk::MeshOptConfig{},
                            const smvk::MeshletConfig& meshlets = smvk::MeshletConfig{},
                            int coordFix = 0,
                            std::vector<int>* outPlaceholderNodes = nullptr,
                            // Every failure (unresolved source, parse error, skipped command in
                            // a referenced .tour, cycle...) collected for the editor's reference
                            // list; nullptr keeps the stderr-only behavior.
                            std::vector<std::string>* outIssues = nullptr,
                            // Canonical RESOLVED source per top-level reference (in doc.references
                            // order; empty when the source did not resolve). Lets path-solver /
                            // symlink users verify what actually bound versus what the tour says.
                            std::vector<std::string>* outResolvedSources = nullptr,
                            // KTX conversion: autoKtx gates in-process conversion of non-KTX
                            // sources (default on); fileNodes carries cooked file-node records
                            // for conversion intent (null = usage inference only). Appended last
                            // so existing positional callers keep compiling. artifactCache: the
                            // registry store hook (null = no acceleration).
                            bool autoKtx = true,
                            const std::vector<tour::FileNode>* fileNodes = nullptr,
                            SourceArtifactCache* artifactCache = nullptr,
                            // GUID resolver (see SourceGuidResolver): identity-first reference
                            // resolution; null = path-only (cooker/baker/tests).
                            SourceGuidResolver* guidResolver = nullptr,
                            // Importer data out (see SourceImportImage): one row per referenced
                            // image across EVERY import in the chain (root + nested references),
                            // with the (material, slot) users. Null = no record. Appended last so
                            // existing callers keep compiling.
                            std::vector<SourceImportImage>* outImages = nullptr,
                            // Content root (host-mode resolution): RELATIVE reference sources
                            // resolve against this BEFORE the process CWD — the project owns the
                            // content tree and tours record project-relative sources
                            // ("content/models/..."). Empty = CWD-first (the old behavior, which
                            // silently bound the TOOL'S OWN synced content/ copy — the build
                            // dir carries one — instead of the project's cooked .geometry:
                            // meshlets/LOD siblings went missing and every tour pak shipped a
                            // stale scene). Absolute sources and the vfs mode are unaffected.
                            const std::string& contentRoot = std::string(),
                            // PARTITIONED-FAMILY OUTPUT (P1): a reference whose manifest is a
                            // partitioned family (geometry.<part> rows) builds each part into
                            // its OWN bounded cluster instead of the caller's cluster. Those
                            // clusters are APPENDED here (parallel with outPartSceneNames) for
                            // the caller to serialize/register beside the main cluster — the
                            // authoring layer stays agnostic of the parts. Null = the legacy
                            // single-cluster behavior (every reference lands in `cluster`).
                            std::vector<std::unique_ptr<tour::WorldPage>>* outPartPages = nullptr,
                            std::vector<std::string>* outPartSceneNames = nullptr);

inline void GltfToCluster(
    smvk::ResourceManager& ctx,
    const tinygltf::Model& inModel,
    std::filesystem::path inGltfModelPath,
    tour::WorldPage& out,
    const smvk::MeshOptConfig& meshOpt = smvk::MeshOptConfig{},
    const smvk::MeshletConfig& meshlets = smvk::MeshletConfig{},
    int coordFix = 0, // 0=engine fix, 1=skip, 2=invert Y, 3=cancel root -90°X + 100x scale
    const glm::mat4& preTransform = glm::mat4(1.0f),
    tour::TextureStreamer* streamer =
        nullptr, // tail-resident uploads when set (see texture_streamer.h)
    SourceArtifactCache* artifactCache = nullptr) {
    smvk::source::Scene sourceScene;
    std::string sourceError;
    if (!DecodeGltfSourceScene(inModel, sourceScene, &sourceError))
        return;
    SourceSceneImporter importer{out, sourceScene, inGltfModelPath};
    importer.setMeshOptConfig(meshOpt);
    importer.setMeshletConfig(meshlets);
    importer.setArtifactCache(artifactCache);
    importer.setCoordFix(coordFix);
    importer.setPreTransform(preTransform);
    importer.setTextureStreamer(streamer);
    // Stamp VFS-style asset URIs ("<path>#mat.N", "<path>#mesh.N/prim.M").
    // setModelUriBase falls back to a content-relative/filename base for
    // absolute host paths (which NormalizeAssetUri rejects) so mesh URIs
    // — and with them LOD chains + meshlets — are never silently dropped.
    // URI-backed materials let tools (e.g. the glTF editor) map runtime
    // materials back to glTF material indices exactly.
    importer.setModelUriBase(inGltfModelPath.generic_string());

    assert(out.m_hierarchy.hierarchy.empty());

    // WorldPage-scene root (index 0, parent = -1). Imported glTF scene roots
    // attach underneath it so addNode() always sees a valid parent index.
    const int root = addNode(out.m_hierarchy, -1, 0);

    out.m_hierarchy.localTransform[root] = glm::mat4(1.0f);
    out.m_hierarchy.globalTransform[root] = glm::mat4(1.0f);

    // The source adapter owns selected-scene root semantics.
    const auto& selectedRoots =
        sourceScene.activeRoots.empty() ? sourceScene.roots : sourceScene.activeRoots;

    importer.preloadTextures();

    for (uint32_t sourceNode : selectedRoots)
        importer.import(int(sourceNode));
    // importer.importNodeRecursive(gltfNode, root, 1);

    // SKIN post pass (the Northlight data path): the node walk recorded
    // every (mesh, node.skin) pair - build the cluster Skeleton (the
    // gltfNodeMap is fully populated now; the joint nodes may import
    // after the meshes that reference them) + patch the retained
    // uploads' PackedSkinInfluences streams. Before this, skinned glTFs silently
    // imported as static geometry.
    importer.BuildSkinData();

    importer.applyPreTransform(out.m_hierarchy, root);

    ::tour::RebuildStaticCache(out.m_hierarchy);
    ::tour::markAsChanged(out.m_hierarchy, root);
    ::tour::recalculateGlobalTransforms(out.m_hierarchy);
    // (No LOD world-error finalize at import time: cooked sibling errors
    // stay MESH-LOCAL (scale-free) in the artifact - the renderer applies
    // each instance's own world scale at pick time (World::SelectLodIndex).
    // Baking the scene scale in here compounded per re-cook: CookLodSiblings
    // skips meshes that already carry siblings, so the loaded world-scaled
    // errors flowed through the finalize again each run and shrank by the
    // node scale per pass - Sponza's 0.008 root = 125x/run, and the picker
    // served the coarsest LOD centimeters from the camera.)
    // Flush batched uploads (256MB threshold, or manual at end of whole scene)
    if (out.ctx_)
        out.ctx_->FlushUploads();
}
