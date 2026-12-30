// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <Engine/Asset/compression.h>
#include <Engine/Vfs/vfs.h>
#include <Engine/smvk.h> // smvk::TextureStreamMeta (v4 tail-upload digest form)

#include <glm/glm.hpp>

#include <mutex>

namespace tour {
class LinearAllocator; // the streaming staging buffer's reserved-memory allocator
} // namespace tour

namespace tour {
// (namespace/RHI boundary audit) fully qualified - no broad
// using-directive (R6-gated).

// ---------------------------------------------------------------------------
// .pak container: a mountable mini-filesystem for cooked clusters.
//
// Layout (all integers little-endian, all blobs 16-byte aligned):
//
//   Header  (32 B): magic "SMPA", u32 reserved, u32 flags, u64 tocOffset,
//                   u64 tocCount, u32 reserved
//   Blobs   : [payload bytes ...] (opaque to this layer; see
//             Engine/Asset/cluster_serializer.h for Scene/Mesh/Material/
//             Texture/Light blob encodings). Each blob is a PAGE: an
//             independently verifiable, independently readable extent -
//             the per-entry contentCrc in the TOC is its integrity, and
//             PakReader::OpenFile reads any single page positionally
//             without the rest of the file.
//   TOC     : tocCount × { u64 pathHash, u32 kind, u32 flags,
//                          u64 offset, u64 size, u32 slot,
//                          u32 contentCrc, u32 pathLen, path bytes }
//   Footer  (24 B): u64 tocOffset, u64 tocCount, u32 tocCrc,
//                   u32 magic "KPMA"
//                   (tocCrc covers ONLY the TOC bytes - the mount
//                   validates the small metadata cheaply; every blob
//                   verifies through its own contentCrc at FETCH time,
//                   the lazy per-page contract. VerifyAll() is the
//                   explicit full-image policy for deployment gates.)
//
// NO FORMAT VERSIONS: the magic IS the version. A breaking format change
// bumps the trailing magic char and the reader fails closed on
// mismatch — content is recooked from zero, never migrated. (The
// reserved header slots stay zero.) ONE CANONICAL PATH: the reader
// accepts exactly ONE magic; there are no legacy-epoch acceptances.
// SMP5 (the decal-entity break): PakAssetKind::Decal blobs + the scene
//   blob's v11 decal-link section.
// SMP6 (the tiled-terrain break): PakAssetKind::Terrain blobs (H-tile
//   height/mask payloads + the terrain/meta blob).
// SMP7 (the scene-tables break): the pak scene blob's mesh/material
//   link sections are sourced from the typed scene tables (and the
//   legacy .scene format's association sections went row-native).
// SMP8 (the paged break): per-entry contentCrc (lazy page verification
//   replaces the whole-image CRC at mount), stable per-entry slots,
//   the PakAssetKind::Plan mesh-plan join blob, and the file-backed
//   OpenFile (positional page reads). Every SMP7-or-older pak fails
//   closed at the magic - content recooks from zero.
//
// TOC pathHash = FNV-1a64 over the normalized VFS path (textures: the
// original file path, e.g. "textures/brick.ktx2"). The full path string is
// kept in the TOC for debugging and collision-safe lookup. `slot` is the
// entry's STABLE ordinal (assigned at cook, preserved across appends) -
// the compiled-plan addressing of the pak-vNext work keys pages by slot,
// never by TOC position. `contentCrc` is the CRC-32 of the entry's STORED
// bytes (the LZ4 wrapper included when compressed).
//
// VFS interop: PakBackend serves the VFS-addressable kinds (texture,
// sound, shader, audiograph, spriteset, statemachine, navmesh, particleeffect, sdf,
// shape, anim) through the smvk::IVfsBackend interface (returns the
// embedded .ktx2 / raw .wav / raw compiled-shader / authored-text bytes
// for the original VFS path), so materials in one pak can reference
// textures stored in another pak via plain VFS paths, emitters the
// same for sounds, graphs the same for .audiograph files, and the
// shader library the same for engine/project shader packages.
// Scene/Mesh/Material blobs are cluster-internal and are consumed
// through PakReader by the cluster deserializer, not via VFS file
// reads.
// ---------------------------------------------------------------------------

// Mesh blobs carry trailing meshlet sections and the Scene blob a
// trailing static-subtree section (see cluster_serializer.cpp); a TOC
// entry with PakEntryFlag_Lz4 stores `u64 uncompressedSizeLE + LZ4 block
// bytes` (see compression.h) and the reader decompresses transparently.
// Mesh blobs carry PACKED SoA streams (PackedVertexPosition[] + PackedVertexShading[] +
// u32[] — the exact GPU heap layout, plus blob-relative subrange offsets)
// stored UNCOMPRESSED, so the payload bytes are direct pak-image subspans
// and the loader stages them with pure offset math (BulkCopyBuffer
// content = the pak image). Texture blobs append a digest header (tail
// mip split) so the loader uploads only the coarse-mip tail; digest-less
// blobs (e.g. bakery-appended textures) keep the full-resident path.
// A breaking change to any of this bumps the magic below (never a
// version field); content recooks from zero.
inline constexpr uint32_t kPakMagic =
    0x41504D53; // "SMPA" LE (v10: +LOD shadowOnly; +semantic kind ranges)
inline constexpr uint32_t kPakFooterMagic = 0x414D504B; // "KPMA" LE
// The per-pak MESH PLAN blob's reserved TOC path (SMP8): the cooked
// family -> member join (see PakMeshPlanFamily). A fixed reserved
// path, not a cluster-local one - one plan per PAK.
inline constexpr const char* kPakMeshPlanPath = "#meshplan";
// The per-pak IDENTITY TABLE blob's reserved TOC path: the pak's
// content-identity rows (see PakAssetIdRow + WriteAssetIdsBlob) —
// the discovery lane's metadata (a fixed reserved path, one per pak,
// exactly like #meshplan / #schemas).
inline constexpr const char* kPakAssetIdsPath = "#ids";
// The per-pak WORLD MANIFEST blob's reserved TOC path: the scene-list
// table (see WorldManifestRow + WorldManifestView) — one per pak,
// fixed reserved path, exactly like #meshplan / #schemas / #ids.
inline constexpr const char* kPakWorldManifestPath = "#world";

// SMPA: sparse semantic kind ranges; zero is the unset sentinel.
// Unassigned values are reserved for future insertions, not valid entries.
// Any incompatible wire change bumps the magic; recook from zero.
enum class PakAssetKind : uint32_t {
    Nil = 0,

    // Scene / level roots.
    Scene = 10,
    // LEVEL (the exploration spike): ONE composite blob per pak packing
    // a playable unit — the scene payload + its baked data blobs
    // (cubemap set manifest + KTX2 rows, GI payloads, terrain meta...)
    // as inline sub-blobs addressed by their canonical keys
    // (gi/cubemaps/<id>.* etc.). The LEVEL owns the data (ID-keyed:
    // levels/<name>.level); the scene-stem bake-file association dies at
    // the pak level. See Asset/level.h for the blob format + accessors.
    Level = 11,
    // WORLDMANIFEST (the world's scene-list table): ONE blob per pak at the
    // reserved path kPakWorldManifestPath ("#world") carrying the pak's
    // FIXED-SIZE WorldManifestRow table — the content HASH, AABB and
    // node/mesh counts of every scene, in scene-index order. The camera-
    // streaming planner indexes it by OFFSET (never a TOC search, never a
    // name search) and addresses bricks by their content hash. WorldPage-
    // internal, invisible to the VFS backends.
    WorldManifest = 12,

    // Geometry and placement.
    Mesh = 20,
    Shape = 21,           // authored .shape spline / point cloud / primitive text
    Sdf = 22,             // versioned mesh-local .geometry.sdf derived volume
    ShapePlacements = 23, // cooked .tour scene-owned placements (not VFS)
    // BAKED PLACEMENT (the authored PointInstancer cloud): one blob per
    // .geometry family at "<stem>.baked_placement_cooked" carrying the
    // cooked BakedPlacementCooked (resolved physical index ranges + bounds +
    // bucketed tiles). WorldPage-internal, invisible to the VFS backends —
    // read via PakReader::Find by path (the host derives it from the
    // .geometry family path), never by content id.
    BakedPlacement = 24,

    // Materials and render resources.
    Material = 40,
    Texture = 41,
    // SHADER (the compiled-shader asset kind): one blob per compiled
    // shader stage/variant, keyed by its original VFS path (the same
    // "content/shaders/<file>.spv" strings every consumer already
    // uses), payload = the raw compiled bytecode (SPIR-V on the
    // Vulkan backend — NEVER wrapped in a texture payload). A VFS-
    // addressable kind: PakBackend serves
    // Shader blobs by path through the same Exists/TryRead/ListDir/
    // Stat surface, and the engine shader library (Engine/Utils/
    // shader_library.h) reads + VALIDATES them (the SPIR-V magic on
    // the Vulkan backend; DXIL carries its own DXBC magic). The
    // engine-owned package (engine-shaders.pak — the build's
    // declared-output list) is a MANDATORY runtime dependency of
    // every graphics host.
    Shader = 42,
    SpriteSet = 43,
    // SKYBOX (the authored procedural-sky asset kind): one blob per
    // .skybox file, keyed by its original VFS path, payload = the
    // authored JSON text verbatim (SkyboxAsset — see
    // Engine/Scene/skybox_asset.h; validated at pack time). A VFS-
    // addressable kind: PakBackend serves Skybox blobs by path so
    // scenes/worlds resolve SceneEnv::skyboxUri cross-pak exactly like
    // textures and audio graphs.
    Skybox = 44,

    // Lighting and cameras.
    // Cooked punctual light (KHR_lights_punctual). One blob per light,
    // keyed by its asset URI — loaded back into the WorldPage lights pool
    // exactly like Mesh blobs (see cluster_serializer.cpp).
    Light = 60,
    // Authored camera (editor camera node). One blob per camera, keyed
    // by its asset URI — loaded back into the WorldPage cameras pool
    // exactly like Light blobs (see cluster_serializer.cpp).
    Camera = 61,
    // Authored decal (editor/app decal node). One blob per decal, keyed
    // by its asset URI — loaded back into the WorldPage decals pool
    // exactly like Light blobs (see cluster_serializer.cpp). The SHAPE
    // rides the node transform (scene-blob decal links), the blob carries
    // the look (texture URIs + material knobs).
    Decal = 62,
    // Cooked GI registry: one per independent world or shared partition set, naming the bakes
    // (probe volumes / lightmap atlases under content/gi/) the packed
    // scenes were cooked against. Invisible to the VFS backends (they only
    // serve Texture blobs); read via ParseGiRegistryBlob / ListPakScenes
    // style discovery, never via file reads.
    Gi = 63,

    // World / terrain pages.
    // Tiled terrain (SMP6): H-tile height/mask payloads + the single
    // terrain/meta blob. Paths are terrain/h_XX_ZZ, terrain/m_XX_ZZ and
    // terrain/meta (see Rendergraph/terrain_meta.h). Stored UNCOMPRESSED
    // or LZ4 like any other blob (height RGBA8 deltas compress well).
    Terrain = 80,
    MapManifest = 81, // cooked world-wide Map ID, tile count and persistent placement index
    MapTile = 82,     // cooked Map tile placement pages (logical world-cell content, not VFS)
    EnvTile = 83,     // cooked immutable 64m environment-volume candidate page (not VFS)

    // Audio.
    // SOUND (the audio asset kind): one blob per .wav sound asset,
    // keyed by its original VFS path, payload = the raw .wav bytes
    // (LoadWavFromMemory decodes whatever SDL accepts — any rate/
    // channel count/bit depth, converted at load). A VFS-addressable
    // kind: PakBackend serves Sound blobs
    // by path so cross-pak sound resolution + the runtime façade's
    // ReadAsset(project::sounds::*) flow exactly like textures. The
    // COOKED SCENE references sounds by their stable numeric content
    // id (the scene blob's audio section) — never by path — and the
    // per-pak "#ids" table carries the id -> (pak, path) join.
    Sound = 100,
    // AUDIOGRAPH (the authored audio-graph asset kind): one blob per
    // .audiograph file, keyed by its original VFS path, payload = the
    // AUTHORED TEXT VERBATIM (the strict parser — engine/Engine/Asset/
    // audiograph.h — validates it at pack time, the corrupt-refused
    // discipline; the runtime parses after ReadAsset). A VFS-
    // addressable kind: PakBackend
    // serves AudioGraph blobs by path so graphs resolve cross-pak
    // exactly like sounds. A graph's SOURCE nodes reference sound
    // assets by VFS path (resolved loudly at instance create through
    // the same registry), never by stamped numeric id.
    AudioGraph = 101,

    // Animation and gameplay.
    Anim = 120,           // VFS-addressable authored .anim clip (raw tourAnim text)
    StateMachine = 121,   // immutable authored gameplay transition graph
    NavMesh = 122,        // immutable precomputed navigation triangles
    ParticleEffect = 123, // compiled emitter programs, resources and parameters

    // Package metadata.
    // PLAN (SMP8, the cooked mesh-plan join): ONE blob per pak at the
    // reserved path kPakMeshPlanPath ("#meshplan") carrying the
    // family -> member table the cook resolves (see
    // WriteMeshPlanBlob/ParseMeshPlanBlob): which Mesh blobs make up
    // each .geometry family, with LOD indices. The runtime mesh join
    // (the AssetStore's family acquire) reads the PLAN - never a TOC
    // string-prefix scan (the consolidated architecture's "resolve
    // ambiguity while cooking; no runtime name search"). WorldPage-
    // internal like Scene/Mesh: consumed through PakReader, invisible
    // to the VFS backends.
    Plan = 140,
    // SCHEMA (the project-defined node-schema registry): ONE blob per
    // pak at the reserved path kPakSchemaRegistryPath ("#schemas")
    // carrying the cooked schema LAYOUTS (Engine/Scene/node_schema.h)
    // the project's scenes were authored against — the runtime + the
    // generated project::types PODs decode the scene blob's v19
    // schema-association rows against it. WorldPage-internal, invisible
    // to the VFS backends.
    Schema = 141,
    // IDENTITY (the per-pak content-identity table): ONE blob per pak
    // at the reserved path kPakAssetIdsPath ("#ids") carrying the
    // pak's PakAssetIdRow set — the stable ids + kinds + logical paths
    // (and optionally the cooked scene names) the pak OWNS. The
    // DISCOVERY lane's metadata (the .tapp [ids] successor): a
    // session builds its record table from the paks themselves
    // (ContentRegistry::DiscoverPak — the light mount + one page
    // read, no manifest, no whole-image load). WorldPage-internal,
    // invisible to the VFS backends.
    Identity = 142,
    IndependentWorlds = 143, // #independent-worlds: scenes are alternatives, never stream siblings
    Settings = 144,          // optional session defaults, stored at kPakSettingsPath
    CandidateNotes = 145,    // optional editor review overlay, never a release input
};

// A real wire kind must be assigned explicitly (not Nil or a reserved gap).
constexpr bool IsPakAssetKind(PakAssetKind kind) {
    switch (kind) {
    case PakAssetKind::Scene:
    case PakAssetKind::Level:
    case PakAssetKind::WorldManifest:
    case PakAssetKind::CandidateNotes:
    case PakAssetKind::Settings:
    case PakAssetKind::IndependentWorlds:
    case PakAssetKind::Mesh:
    case PakAssetKind::Shape:
    case PakAssetKind::Sdf:
    case PakAssetKind::ShapePlacements:
    case PakAssetKind::BakedPlacement:
    case PakAssetKind::Material:
    case PakAssetKind::Texture:
    case PakAssetKind::Shader:
    case PakAssetKind::SpriteSet:
    case PakAssetKind::Skybox:
    case PakAssetKind::Light:
    case PakAssetKind::Camera:
    case PakAssetKind::Decal:
    case PakAssetKind::Gi:
    case PakAssetKind::Terrain:
    case PakAssetKind::MapManifest:
    case PakAssetKind::MapTile:
    case PakAssetKind::EnvTile:
    case PakAssetKind::Sound:
    case PakAssetKind::AudioGraph:
    case PakAssetKind::Anim:
    case PakAssetKind::StateMachine:
    case PakAssetKind::NavMesh:
    case PakAssetKind::ParticleEffect:
    case PakAssetKind::Plan:
    case PakAssetKind::Schema:
    case PakAssetKind::Identity:
        return true;
    default:
        return false;
    }
}
static_assert(static_cast<uint32_t>(PakAssetKind{}) == 0);

enum PakEntryFlags : uint32_t {
    PakEntryFlag_None = 0,
    // Blob payload is `u64 uncompressedSizeLE + LZ4 block bytes`
    // (see compression.h). Payload() returns the decompressed bytes.
    PakEntryFlag_Lz4 = 1u << 0,
};

struct PakTocEntry {
    uint64_t pathHash = 0;
    PakAssetKind kind = PakAssetKind::Nil;
    uint32_t flags = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    // SMP8: the entry's STABLE ordinal (assigned at cook, preserved
    // across AppendPakBlobs grows) and the CRC-32 of its STORED bytes
    // (the page integrity - verified at FETCH time, never at mount).
    uint32_t slot = 0;
    uint32_t contentCrc = 0;
    smvk::VfsPath path;
};

uint64_t PakHashPath(const std::string& normalizedPath);
uint32_t PakCrc32(const void* data, size_t size);
// Shared lookup order for untyped VFS reads and directory enumeration.
inline constexpr PakAssetKind kPakVfsKinds[] = {PakAssetKind::Texture,
                                                PakAssetKind::Sound,
                                                PakAssetKind::Shader,
                                                PakAssetKind::AudioGraph,
                                                PakAssetKind::SpriteSet,
                                                PakAssetKind::Skybox,
                                                PakAssetKind::StateMachine,
                                                PakAssetKind::NavMesh,
                                                PakAssetKind::ParticleEffect,
                                                PakAssetKind::Sdf,
                                                PakAssetKind::Shape,
                                                PakAssetKind::Anim};
// Textures unwrap to .ktx2 bytes. Other VFS kinds serve their raw payload.
std::optional<std::vector<uint8_t>> PakServeVfsBytes(PakAssetKind kind,
                                                     std::span<const uint8_t> payload,
                                                     const std::string& path);
// CRC-32 of A||B from the CRCs of the parts (zlib crc32_combine style:
// GF(2) zeros-operator matrices over the reflected CRC-32 polynomial).
// len2 is the byte length covered by crc2. Public for tests; the reader
// uses it to fold worker-computed chunk CRCs.
uint32_t PakCrc32Combine(uint32_t crc1, uint32_t crc2, uint64_t len2);
// Same result as PakCrc32, but computed chunk-parallel on a short-lived
// worker pool and folded with PakCrc32Combine. Used by PakReader::Open for
// multi-GB images where the serial table walk would dominate startup.
// chunkBytes overrides the split (default 8 MB; tests use small splits).
uint32_t PakCrc32Parallel(std::span<const uint8_t> data,
                          size_t chunkBytes = 8ull * 1024ull * 1024ull);

// Per-blob placement of an appended payload (direct-read addressing:
// with PakEntryFlag_None the bytes at [offset, offset+size) ARE the
// payload, no TOC walk needed).
struct PakAppendInfo {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// ---- THE COOKED MESH PLAN (SMP8, the family -> member join) ---------------
// One Plan-kind blob per pak (kPakMeshPlanPath) mapping each .geometry
// FAMILY (the [ids] mesh row's path - the public MeshKey's identity)
// to its cooked MEMBER blobs (base + /lodN siblings) with LOD indices.
// The cook resolves the ambiguity ONCE; the runtime join is a plan
// lookup, never a TOC string-prefix scan (the consolidated content
// architecture's contract).
struct PakMeshPlanMember {
    std::string tocPath;   // the Mesh blob's full pak URI
    uint32_t lodIndex = 0; // 0 = the base mesh
};
struct PakMeshPlanFamily {
    std::string familyPath; // the .geometry path (the [ids] row path)
    std::vector<PakMeshPlanMember> members;
};
// Blob encoding (LE): 'MPLN' u32 magic | u32 version(=1) | u32
// familyCount | per family: u32 pathLen | path | u32 memberCount |
// per member: u32 pathLen | tocPath | u32 lodIndex. End-exact.
std::vector<uint8_t> WriteMeshPlanBlob(const std::vector<PakMeshPlanFamily>& families);
bool ParseMeshPlanBlob(std::span<const uint8_t> blob,
                       std::vector<PakMeshPlanFamily>& out,
                       std::string& err);

// ---- THE PER-PAK IDENTITY TABLE (the "#ids" registry blob) ---------------
// One Identity-kind blob per pak (kPakAssetIdsPath) carrying the
// CONTENT-IDENTITY rows the pak owns — the per-pak successor of the
// .tapp [ids] table (the consolidated content architecture's
// discovery lane): a session can build its whole record table from
// the paks themselves, no manifest. `id` + `kind` use the SHARED ABI
// (smvk::kCatalogKind* — the same bytes the manifest's kind strings
// and the generated project.h's AssetKind enum carry); `path` is the
// LOGICAL path (project-relative, the join key); scene rows MAY
// carry the cooked scene's name (empty = the single-scene inference
// the scene join already performs — multi-scene paks without names
// refuse at load time, recook).
struct PakAssetIdRow {
    uint64_t id = 0;
    uint8_t kind = 0;      // Nil until assigned a real catalog kind
    std::string path;      // the logical path (project-relative)
    std::string sceneName; // scene rows: the cooked name (may be empty)
};
// Blob encoding (LE): 'IDTR' magic | u32 version(=1) | u32 rowCount |
// per row: u64 id | u8 kind | u32 pathLen | path bytes |
// u32 nameLen | name bytes. End-exact.
[[nodiscard]] std::vector<uint8_t> WriteAssetIdsBlob(const std::vector<PakAssetIdRow>& rows);
// False + err on: short/malformed input, a bad magic/version, a row
// whose id is 0, whose kind is Nil/unknown, or whose path is
// empty. End-exact (trailing bytes = malformed).
bool ParseAssetIdsBlob(std::span<const uint8_t> blob,
                       std::vector<PakAssetIdRow>& out,
                       std::string& err);

// ---- THE PER-PAK WORLD MANIFEST (the scene-list table) -------------------
// One WorldManifest-kind blob per pak at kPakWorldManifestPath: a FLAT,
// FIXED-SIZE table of the pak's scenes (row index == the scene index == the
// LoadPageFromPak scene index). Every row is 40 bytes: u64 contentHash |
// 6 x f32 aabb (min.xyz, max.xyz) | u32 nodes | u32 meshes. No variable-
// length fields (the scene NAMES live in the scene list, not here), so the
// runtime indexes a row by OFFSET arithmetic — no copy, no search, no
// per-row allocation.

// The cook-side fixed-size row (accumulated by the serializer).
struct WorldManifestRow {
    uint64_t contentHash = 0; // the scene's stable content id (hash-based address)
    glm::vec3 aabbMin{0.0f};
    glm::vec3 aabbMax{0.0f};
    uint32_t nodes = 0;
    uint32_t meshes = 0;
    // Streaming-budget accounting (v2): the scene's aggregate geometry, so the
    // page streamer's admission gate can bound the RESIDENT monoblock exactly
    // (the old estimate extrapolated a per-mesh average and under-counted the
    // terrain pages, oversubscribing the static heaps).
    uint64_t vertexCount = 0; // packed vertices (pos + shading, one each)
    uint64_t indexBytes = 0;  // u32 index bytes
};

// The runtime view: borrowed bytes of the "#world" blob + the scene count.
// Every access is OFFSET arithmetic (O(1), allocation-free). The bytes must
// outlive the view (they are the PakReader's payload span).
struct WorldManifestView {
    std::span<const uint8_t> bytes;
    uint32_t sceneCount = 0;
    static constexpr size_t kRowBytes = 56;

    bool Valid() const {
        return sceneCount != 0 && bytes.size() >= 12 + size_t(sceneCount) * kRowBytes;
    }
    const uint8_t* Row(uint32_t i) const {
        return bytes.data() + 12 + size_t(i) * kRowBytes;
    }
    uint64_t ContentHash(uint32_t i) const {
        uint64_t h = 0;
        std::memcpy(&h, Row(i), 8);
        return h;
    }
    void Aabb(uint32_t i, glm::vec3& mn, glm::vec3& mx) const {
        const uint8_t* p = Row(i) + 8;
        std::memcpy(&mn.x, p + 0, 4);
        std::memcpy(&mn.y, p + 4, 4);
        std::memcpy(&mn.z, p + 8, 4);
        std::memcpy(&mx.x, p + 12, 4);
        std::memcpy(&mx.y, p + 16, 4);
        std::memcpy(&mx.z, p + 20, 4);
    }
    uint32_t Nodes(uint32_t i) const {
        uint32_t n = 0;
        std::memcpy(&n, Row(i) + 32, 4);
        return n;
    }
    uint32_t Meshes(uint32_t i) const {
        uint32_t m = 0;
        std::memcpy(&m, Row(i) + 36, 4);
        return m;
    }
    uint64_t VertexCount(uint32_t i) const {
        uint64_t v = 0;
        std::memcpy(&v, Row(i) + 40, 8);
        return v;
    }
    uint64_t IndexBytes(uint32_t i) const {
        uint64_t b = 0;
        std::memcpy(&b, Row(i) + 48, 8);
        return b;
    }
};

// Blob encoding (LE): 'WMAN' u32 magic | u32 version(=1) | u32 sceneCount |
// per scene: u64 contentHash | 6 x f32 aabb | u32 nodes | u32 meshes.
// End-exact; every row is kRowBytes (40) bytes.
std::vector<uint8_t> WriteWorldManifestBlob(const WorldManifestRow* rows, size_t count);
// Reads the pak's "#world" manifest into a directly-addressable view.
// nullopt on error (or no manifest); the view's bytes borrow the reader.
class PakReader;
std::optional<WorldManifestView> ReadWorldManifest(const PakReader& reader,
                                                   std::string* err = nullptr);

// Append-grow: adds blobs to a pak FILE on disk (created when missing
// or empty), keeping the image valid for PakReader::Open at all times.
// Entries are stored UNCOMPRESSED so registry-tracked (offset, size)
// reads stay direct. Duplicate uris REPLACE their TOC entry (the TOC
// stays unique-by-path; first-match Find keeps resolving) — the
// superseded payload becomes dead space (cache GC compacts later).
//
// Crash ordering (read exactly — the old text overpromised): payloads
// land after every live old byte (nothing live is overwritten), then
// the new TOC, then the header patch, then the footer + the
// truncating resize. PakReader::Open accepts the footer ONLY at the
// physical end of the file, so from the FIRST payload write until the
// final footer+resize the old footer is buried and an interrupted
// append leaves a file that FAILS Open. The previous contents' BYTES
// all survive — direct (offset, size) reads (the artifact registry's
// addressing) keep resolving across any crash — and a later append
// heals the file with a fresh footer. No in-place write ordering can
// do better: the footer must end up at the new end, so mid-append the
// file is inherently footer-less; a crash-safe grow would need
// build-in-temp + atomic replace, which the cache's append frequency
// against multi-GB class paks does not justify. Torn header writes
// remain possible (the header is the one live range rewritten); the
// scratch store treats a pak that fails PakReader::Open as disposable
// and re-cooks from sources.
// out receives one (offset, size) per blob, in order.
bool AppendPakBlobs(const std::string& pakPath,
                    PakAssetKind kind,
                    const std::vector<std::pair<std::string, std::span<const uint8_t>>>& blobs,
                    std::vector<PakAppendInfo>& out,
                    std::string& err);

// TextureBlob payload encoding (shared by the serializer and PakBackend):
// v3 shape:  u32 uriLen | uri bytes | i32 magFilter | i32 minFilter |
//            i32 wrapS | i32 wrapT | u64 ktxSize | ktx bytes
// v4 shape:  ... | i32 wrapT | u32 digestLen | digest bytes |
//            u64 ktxSize | ktx bytes
// digestLen == 0 (or no digest field at all) marks a legacy/digest-less
// payload — the texture loads through the ktx-parse full-resident path.
// digestLen > 0 carries the v4 tail-upload digest (see PakTextureDigest):
// the loader creates the tail-resident image objects straight from it
// (no KTX parse) and uploads only the coarse-mip tail; the embedded
// ktx is always GPU-ready (transcoded at cook) and carries the tops
// for the streamer's demand upgrades.
// ParseTexturePayload accepts the v3 shape AND the digest-less v4 shape
// (digest empty); ParseTexturePayloadV4 additionally requires + parses
// the digest. Both shapes validate end-exact; false on any malformation.
struct PakTexturePayload {
    std::string uri;
    int32_t magFilter = -1;
    int32_t minFilter = -1;
    int32_t wrapS = -1;
    int32_t wrapT = -1;
    std::span<const uint8_t> digest; // empty when digest-less
    std::span<const uint8_t> ktxBytes;
};
bool ParseTexturePayload(std::span<const uint8_t> payload, PakTexturePayload& out);
bool ParseTexturePayloadV4(std::span<const uint8_t> payload, PakTexturePayload& out);
std::vector<uint8_t> BuildTexturePayload(const std::string& uri,
                                         int32_t magFilter,
                                         int32_t minFilter,
                                         int32_t wrapS,
                                         int32_t wrapT,
                                         std::span<const uint8_t> ktxBytes);
// v4 form (always writes digestLen, empty or not; the serializer always
// passes a digest for transcodeable sources).
std::vector<uint8_t> BuildTexturePayloadV4(const std::string& uri,
                                           int32_t magFilter,
                                           int32_t minFilter,
                                           int32_t wrapS,
                                           int32_t wrapT,
                                           std::span<const uint8_t> ktxBytes,
                                           std::span<const uint8_t> digest);

// v4 tail-upload digest record (smvk::TextureStreamMeta serialization; fixed
// u32/u64 fields, 16 B per region row):
//   u32 kind(=1) | u32 tailFirstMip | u32 residentMips |
//   u32 baseWidth | u32 baseHeight | u32 baseDepth | u32 numLevels |
//   u32 ktxLayers | u32 numFaces | u32 ktxVkFormat | u32 transferSrgb |
//   u32 dims | u32 cubemap | u32 regionCount |
//   rows: u64 bufferOffset | u32 mip | u32 arrayLayer
bool BuildTextureDigest(const smvk::TextureStreamMeta& meta, std::vector<uint8_t>& out);
bool ParseTextureDigest(std::span<const uint8_t> digest, smvk::TextureStreamMeta& out);

// Incremental pak builder (cooker side).
//
// Two mutually exclusive modes:
//   * In-memory (default): AddBlob accumulates every payload, Finalize()
//     returns the whole image. Fine for tests and small paks, but O(pak)
//     memory — the multi-GB island class must NOT use this.
//   * Streaming: BeginFile() opens the output and writes the header, then
//     every AddBlob streams its (possibly compressed) payload straight to
//     the file through a bounded staging buffer that FLUSHES whenever it
//     exceeds kFlushThreshold (512 MB). FinishFile() writes the TOC +
//     footer, patches the header and closes. Peak memory is O(largest
//     blob + kFlushThreshold), never O(pak). The two modes produce
//     byte-identical images (pinned by test_pak.cpp).
class PakWriter {
  public:
    // flushThresholdBytes: the hard flush threshold for the streaming path.
    // Tests pass a tiny value to exercise the flush loop without writing
    // half a gigabyte; production uses the default. OUT-OF-LINE (pak.cpp):
    // the unique_ptr<LinearAllocator> member's exception-safety destructor
    // needs the complete type.
    explicit PakWriter(size_t flushThresholdBytes = kFlushThreshold);
    ~PakWriter();
    // Move operations are OUT-OF-LINE (defined in pak.cpp): the streaming
    // buffer holds a forward-declared LinearAllocator behind a unique_ptr,
    // so the move-assignment's delete needs the complete type.
    PakWriter(PakWriter&&);
    PakWriter& operator=(PakWriter&&);
    PakWriter(const PakWriter&) = delete;
    PakWriter& operator=(const PakWriter&) = delete;

    // Payloads are moved. Path is normalized; empty/invalid paths fail.
    // storeUncompressed forces flags == None regardless of SetCompression:
    // v4 direct-addressed blobs (packed-SoA mesh streams) must stay
    // byte-identical subspans of the pak image — compressing them would
    // break the offset-table load path.
    bool AddBlob(PakAssetKind kind,
                 const std::string& path,
                 std::vector<uint8_t> payload,
                 bool storeUncompressed = false);
    // LZ4 compression for subsequently added blobs (default: None).
    // Blobs below kCompressMinBytes or that do not shrink stay stored
    // verbatim (flags == None), so tiny blobs never grow.
    void SetCompression(smvk::PakCompression mode, int lz4Acceleration = 1) {
        compression_ = mode;
        lz4Acceleration_ = lz4Acceleration < 1 ? 1 : lz4Acceleration;
    }
    smvk::PakCompression Compression() const {
        return compression_;
    }
    size_t EntryCount() const {
        return metas_.size();
    }
    size_t CompressedEntryCount() const;
    const std::vector<PakTocEntry>& Entries() const {
        return metas_;
    }

    // ---- Streaming mode (the cooker's multi-GB path) --------------------
    // Opens `path` (creating parent dirs is the CALLER's job) and writes
    // the placeholder header. Returns false + *err on open/write failure.
    // Fails if already streaming or if entries were already added in
    // in-memory mode.
    bool BeginFile(const std::string& path, std::string* err);
    // Writes the TOC + footer, patches the header's tocOffset/tocCount,
    // flushes and closes. Returns false + *err on I/O failure.
    bool FinishFile(std::string* err);
    bool Streaming() const {
        return streaming_;
    }
    // The hard flush threshold: once the staging buffer exceeds this many
    // bytes the writer flushes it to disk, bounding peak memory.
    static constexpr size_t kFlushThreshold = 512ull * 1024ull * 1024ull;

    // ---- In-memory mode (tests / small paks) ----------------------------
    // Serializes header+blobs+TOC+footer into one vector. Throws on
    // failure. Fails (throws) if called while streaming.
    std::vector<uint8_t> Finalize() const;

  private:
    struct Pending {
        PakTocEntry meta;
        std::vector<uint8_t> payload;
    };
    // Flushes the staging buffer to the file; false + *err on I/O failure.
    bool FlushBuffer(std::string* err);

    std::vector<Pending> entries_;   // in-memory mode: payloads (metas_ mirrors)
    std::vector<PakTocEntry> metas_; // always populated (metadata, stable order)
    smvk::PakCompression compression_ = smvk::PakCompression::None;
    int lz4Acceleration_ = 1;

    bool streaming_ = false;
    std::ofstream file_;
    size_t flushThreshold_ = kFlushThreshold; // the hard flush threshold
    // The bounded staging buffer: reserved virtual memory from the engine's
    // linear allocator (commit-on-demand, mmap-like), rewound via Mark/Reset
    // each flush. Peak memory is O(largest blob + flushThreshold_), never
    // O(pak). Lazily created on BeginFile.
    std::unique_ptr<tour::LinearAllocator> flushAlloc_;
    size_t flushMark_ = 0;  // the buffer's rewind mark for the current cycle
    uint64_t written_ = 0;  // bytes already flushed to the file
    std::string streamErr_; // first streaming I/O error (sticky)
};

// Parsed pak view over borrowed bytes (the caller keeps the image alive;
// PakBackend keeps a shared image for this reason). LZ4 blobs are
// decompressed LAZILY on first Payload() access into reader-owned
// buffers (guarded by an internal mutex; the decompressed bytes stay
// cached for the reader's lifetime — a returned span is never
// invalidated). Selective by construction: a pak whose consumer only
// touches one scene never pays for the other entries' decompression
// (the old eager Open() decompressed EVERY compressed entry up front,
// dominating preload on multi-GB paks). Decompression failure at
// Payload() time throws (the CRC already verified the image at Open, so
// a bad LZ4 block means a torn write that passed CRC — loud, and the
// host's load path turns it into a failed launch, not a corrupt scene).
//
// SMP8 PAGE VERIFICATION: Open validates the small metadata only
// (magic/header/footer agreement + the TOC CRC); every entry's
// contentCrc verifies at FIRST Payload() fetch (cached - once per
// reader), so a corrupt page fails loudly AT THE PAGE, and a consumer
// that never touches the page never pays its hash. VerifyAll() is the
// explicit whole-image policy (deployment gates). A reader opened over
// a FILE (OpenFile) has no resident image: every fetch is a positional
// page read + verify + cache - the pager's container primitive.
// Shared, read-only contiguous bytes for a loaded pak: either an owned RAM
// copy (the classic preload) or a MEMORY-MAPPED file (the OS pages in only
// the bytes actually touched, so a multi-GB archive is not slurped into RAM).
// Exposes the same data()/size() surface the loader's direct-addressed mesh
// upload reads from with pure offset math; the mapping outlives every span
// borrowed from it.
class PakImage {
  public:
    // Owned-copy form (the caller keeps the bytes alive via `bytes`).
    static std::shared_ptr<const PakImage> FromMemory(
        std::shared_ptr<const std::vector<uint8_t>> bytes);
    // Memory-mapped form: maps `path` read-only. Null + `err` on failure.
    static std::shared_ptr<const PakImage> MapFile(const std::string& path, std::string& err);
    ~PakImage();
    PakImage(PakImage&&) = delete;
    PakImage(const PakImage&) = delete;

    const uint8_t* data() const noexcept {
        return data_;
    }
    size_t size() const noexcept {
        return size_;
    }
    bool empty() const noexcept {
        return size_ == 0;
    }

  private:
    PakImage() = default;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    std::shared_ptr<const std::vector<uint8_t>> owned_; // memory form
    void* view_ = nullptr;                              // mapped view base (null = memory)
    uintptr_t handle_ = 0;                              // platform mapping handle / fd
};

class PakReader {
  public:
    // Validates magic/header/footer/TOC (small + cheap). Nullopt on
    // failure (reason logged). Page bytes verify lazily at Payload.
    static std::optional<PakReader> Open(std::span<const uint8_t> image, std::string& outError);
    // FILE-BACKED open: reads ONLY the header + footer + TOC from the
    // file; every Payload() fetch is a positional page read (verify +
    // cache, lifetime-stable spans like the image-backed form). The
    // page-level container primitive the async pager builds on. A
    // file-backed reader has NO image: ImageData() is null and
    // image-relative consumers (the direct-addressed mesh fast path)
    // must use the image-backed Open.
    static std::optional<PakReader> OpenFile(const std::string& path, std::string& outError);
    ~PakReader();
    PakReader(PakReader&&) noexcept;
    PakReader& operator=(PakReader&&) noexcept;
    PakReader(const PakReader&) = delete;
    PakReader& operator=(const PakReader&) = delete;
    size_t EntryCount() const {
        return entries_.size();
    }
    size_t CompressedEntryCount() const;
    const std::vector<PakTocEntry>& Entries() const {
        return entries_;
    }
    std::vector<const PakTocEntry*> BlobsOfKind(PakAssetKind kind) const;
    const PakTocEntry* Find(PakAssetKind kind, const std::string& normalizedPath) const;
    // The entry by its STABLE slot (the compiled-plan addressing):
    // O(1) through the slot index built at open - never a TOC walk.
    // Null when no entry carries the slot.
    const PakTocEntry* FindBySlot(uint32_t slot) const;
    std::span<const uint8_t> Payload(const PakTocEntry& entry) const;
    // Independent verified page read without persistent materialization.
    // Returns owned bytes; safe for evictable streamed subcell content.
    // Serializes positional file access with normal Payload(), validates
    // content CRC and decodes LZ4, but NEVER fills the lazy page cache.
    std::vector<uint8_t> PayloadCopyUncached(const PakTocEntry& entry) const;
    // One short-lived sequence of verified reads. Payloads borrow the reader
    // image or this sequence's scratch until the next call. Optional lookahead
    // can join adjacent file entries without verifying or decoding them early.
    // Use one batch per worker. No state is installed on the reader.
    class UncachedBatch {
      public:
        explicit UncachedBatch(const PakReader& reader) : reader_(reader) {}
        UncachedBatch(const UncachedBatch&) = delete;
        UncachedBatch& operator=(const UncachedBatch&) = delete;
        std::span<const uint8_t> Payload(const PakTocEntry& entry,
                                         std::span<const PakTocEntry* const> following = {});
        size_t FileReads() const {
            return reads_;
        }

      private:
        friend class PakReader;
        const PakReader& reader_;
        std::vector<uint8_t> fileBytes_, decoded_;
        uint64_t start_{};
        size_t reads_{};
    };
    // The explicit full-verification policy: hashes every entry's
    // stored bytes against its contentCrc (image-backed: in-memory;
    // file-backed: positional reads). False + the first failing path
    // on any corrupt page. NOT the default - the lazy per-page checks
    // own runtime integrity; this is the deployment-gate form.
    bool VerifyAll(std::string& outError) const;
    // The cooked mesh-plan join (the Plan blob at kPakMeshPlanPath):
    // the family's members (base + lodN), or false + err when the pak
    // carries no plan / no such family (a version skew between the
    // catalog and the cooked content - recook).
    bool MeshPlanFamily(const std::string& familyPath,
                        std::vector<PakMeshPlanMember>& outMembers,
                        std::string& outError) const;
    // Base of the loaded image (null for file-backed readers).
    // UNCOMPRESSED entry payloads are subspans of this base at
    // entry.offset — the v4 fast-load path stages geometry straight
    // from here with pure offset math (BulkCopyBuffer content).
    const uint8_t* ImageData() const {
        return image_.data();
    }
    // True when the reader was opened image-backed (an image exists
    // to borrow spans from).
    bool HasImage() const {
        return image_.data() != nullptr;
    }

  private:
    PakReader() = default;
    struct FileHandle; // the fstream wrapper (defined in the impl)
    // The slot index builder (both open paths share it).
    static void BuildSlotIndex(PakReader& r);
    std::span<const uint8_t> image_;
    std::vector<PakTocEntry> entries_;
    // Slot -> entries_ index (built at open; -1 = the slot is
    // unclaimed). The compiled-plan lane's O(1) addressing - never a
    // TOC walk.
    std::vector<int32_t> entriesBySlot_;
    // Lazy per-entry payload materialization (parallel to entries_;
    // sized at Open, filled under lazyMutex_ on first Payload()
    // access and kept for the reader's lifetime — the spans Payload()
    // returns must stay valid, so the cache never evicts). For an
    // image-backed reader only LZ4 entries land here; a FILE-backed
    // reader caches EVERY fetched page (there is no image to borrow
    // from). `done_` marks "materialized" separately from "empty
    // result". Mutable: Payload() is const (callers are const).
    mutable std::vector<std::vector<uint8_t>> decompressed_;
    mutable std::vector<uint8_t> decompressDone_;
    // Per-entry page verification (SMP8): contentCrc checked once per
    // reader at first fetch.
    mutable std::vector<uint8_t> verified_;
    mutable std::unique_ptr<std::mutex> lazyMutex_;
    // File-backed mode: the open file (null for image-backed).
    std::unique_ptr<FileHandle> file_;
};

// smvk::IVfsBackend over a loaded pak image. Serves the VFS-addressable
// kinds (texture / sound / shader / audiograph / spriteset / statemachine /
// navmesh / sdf / shape / anim) by their original VFS path. All other kinds
// are invisible to VFS file reads (Exists() == false) — load them via PakReader.
class PakBackend final : public smvk::IVfsBackend {
  public:
    // Owned-copy convenience overload: wraps `image` in PakImage::FromMemory
    // and delegates to the PakImage form. Kept so existing memory-backed
    // call sites (tests, the registry) compile unchanged.
    static std::shared_ptr<PakBackend> Open(std::shared_ptr<const std::vector<uint8_t>> image,
                                            std::string name,
                                            std::string& outError);
    // Takes shared ownership of the pak image (memory-backed OR mapped).
    static std::shared_ptr<PakBackend> Open(std::shared_ptr<const PakImage> image,
                                            std::string name,
                                            std::string& outError);

    std::string Name() const override {
        return name_;
    }
    bool Exists(const smvk::VfsPath& path) const override;
    std::optional<std::vector<uint8_t>> TryRead(const smvk::VfsPath& path) const override;
    std::vector<smvk::VfsPath> ListDir(const smvk::VfsPath& dir) const override;
    std::optional<smvk::VfsStat> Stat(const smvk::VfsPath& path) const override;
    const PakReader& Reader() const {
        return *reader_;
    }
    // The shared pak image (the reader borrows it; cluster loads pin it
    // so tail-borrowed payloads outlive the backend). Never null on a
    // successfully opened backend.
    [[nodiscard]] std::shared_ptr<const PakImage> Image() const {
        return image_;
    }

  private:
    std::shared_ptr<const PakImage> image_;
    std::optional<PakReader> reader_;
    std::string name_;
};

inline constexpr const char* kPakSettingsPath = "settings.ini";
inline constexpr const char* kIndependentWorldsPath = "#independent-worlds";
inline std::string GiRegistryPath(const std::string& worldStem) {
    return worldStem.empty() ? "<cluster-local>#gi" : "#gi/" + worldStem;
}
inline bool HasIndependentWorlds(const PakReader& reader) {
    return reader.Find(PakAssetKind::IndependentWorlds, kIndependentWorldsPath) != nullptr;
}

} // namespace tour
