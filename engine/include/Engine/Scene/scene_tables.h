// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Typed scene data tables — the target representation of the
// xForNode-map migration (docs/scene_tables_migration.md, Epoch 3).
//
// THE MODEL (the migration's locked decisions):
//   * One DENSE table per authored association kind; each row carries
//     its owning node + the cluster resource index (or inline payload,
//     from Epoch 5 on). Rows are trivially copyable POD — no strings
//     inside rows (Epoch 5's inline payloads take StringRef offsets
//     into a flat string arena), no constructors, no ownership.
//   * ONE row per node per table (the current at-most-one map
//     semantics); different tables coexist on the same node freely —
//     a node is not typed, it ASSOCIATES.
//   * `TransformHierarchy::rowsForNode` is a DERIVED per-node index over the tables
//     — an acceleration structure, never a second source of truth.
//     Rebuild it after any direct table manipulation; the mutators
//     below keep it incrementally correct themselves.
//   * In-memory invalid/sentinel is UINT32_MAX (the house convention —
//     bindless indices, UINT32_MAX handles everywhere). The COOKED
//     per-node table (Epoch 7) uses 0 = absent instead, so a
//     zero-filled region reads as "no association"; the ±1 conversion
//     lives only inside the handwritten writer/reader pair.
//
// DELETION POLICY: swap-and-pop with lookup repair (dense tables stay
// dense, removal is O(1), the moved row's NodeRows entry is fixed up
// in place). Deterministic COOKING (Epoch 7+) writes rows in node
// order regardless of live storage order — the writer sorts, the
// tables don't.
//
// NO templates, NO registration, NO reflection: each table kind gets
// its own handwritten row type, mutators, and (later) serializer +
// inspector. Adding a kind = writing its explicit code (the migration
// rules, docs/scene_tables_migration.md).

#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include <Engine/Scene/scene_node_id.h>
#include <Engine/Scene/scene_payloads.h>

namespace tour {
struct TransformHierarchy;
} // namespace tour
namespace tour {

// Row index into a SceneTables member vector. InvalidRow = no row.
using RowId = uint32_t;
constexpr RowId InvalidRow = 0xFFFFFFFFu;

// Node -> mesh association. `mesh` is the owning WorldPage's
// WorldPageStaticMeshHandle index (cluster scene) or the world
// meshLocations index (merged world scene) — exactly what
// meshForNode stored; the ownership model is unchanged.
// NOTE: material is NOT folded in here. The Epoch 4 audit proved
// material associations exist WITHOUT meshes (tour assignMaterial on
// bare nodes — pinned by test_tour's "replay assign" — and gltf's
// instancing path can set a mesh with no material): two independent
// maps became two independent tables, one owner per fact.
struct MeshRow {
    ::tour::NodeId node = 0;
    uint32_t mesh = 0xFFFFFFFFu;
};

// Node -> material association (the materialForNode override —
// independent of any mesh row on the same node).
struct MaterialRow {
    ::tour::NodeId node = 0;
    uint32_t material = 0xFFFFFFFFu;
};

// Node -> light association (the owning WorldPage's lights pool index —
// what lightForNode stores today).
struct LightRow {
    ::tour::NodeId node = 0;
    uint32_t light = 0xFFFFFFFFu;
};

// Node -> camera association (the owning WorldPage's cameras pool index).
struct CameraRow {
    ::tour::NodeId node = 0;
    uint32_t camera = 0xFFFFFFFFu;
};

// Node -> decal association (the owning WorldPage's decals pool index).
struct DecalRow {
    ::tour::NodeId node = 0;
    uint32_t decal = 0xFFFFFFFFu;
};

// ---- inline-payload rows (Epoch 5) ----
// These carry the AUTHORED PAYLOAD VALUE itself (no pool indirection —
// the definitions are node-local). The indirection rows above are
// trivially copyable; these are plain copyable structs whose payloads
// may hold std::string (the AUTHORING-side structs, see
// scene_payloads.h) — the COOKED representation (Epoch 7) is a
// separate field-wise layout with StringRefs into a string arena,
// never these objects as bytes. Same one-row-per-node contract.

// Node -> authored GI volume (was giVolumeForNode).
struct GiVolumeRow {
    ::tour::NodeId node = 0;
    ::tour::SceneGiVolume volume{};
};

// Node -> authored cubemap capture pin (was cubemapForNode).
struct CubemapRow {
    ::tour::NodeId node = 0;
    ::tour::SceneCubemap cubemap{};
};

// Node -> export/cook settings (was exportForNode; deliberately
// editor/cook-only — never packed into runtime content, preserved
// behavior from the map era).
struct ExportRow {
    ::tour::NodeId node = 0;
    ::tour::SceneExportSettings settings{};
};

// Node -> authored environment look block (was envForNode).
struct EnvRow {
    ::tour::NodeId node = 0;
    SceneEnv environment{};
};

// Node -> authored env-volume shape (was envVolumeForNode).
struct EnvVolumeRow {
    ::tour::NodeId node = 0;
    ::tour::EnvVolume volume{};
};

// Node -> authored audio source (the emitter association; see
// ::tour::SceneAudioSource). Inline payload like giVolume/envVolume: an
// emitter is a node-local definition — no pool, the sounds list is
// asset REFERENCES (the clips themselves are shared pak assets).
struct AudioSourceRow {
    ::tour::NodeId node = 0;
    ::tour::SceneAudioSource source{};
};

// Node -> authored AUDIO ROOM (the environmental-reverb volume; see
// SceneAudioRoom). Inline payload like audioSource/giVolume: the room
// is a node-local definition — at most ONE per node (Set replaces),
// independent of any GiVolumeRow on the same node.
struct AudioRoomRow {
    ::tour::NodeId node = 0;
    SceneAudioRoom room{};
};

// Node -> authored rigid-body and collider settings.
struct PhysicsBodyRow {
    ::tour::NodeId node = 0;
    ScenePhysicsBody body{};
};

// Node -> optional spatial trigger component.
struct TriggerVolumeRow {
    ::tour::NodeId node = 0;
    SceneTriggerVolume trigger{};
};

// Node -> PROJECT-DEFINED SCHEMA ASSOCIATION (the custom-node-schema
// lane, Engine/Scene/node_schema.h + docs/content_as_code.md): a
// typed data block attached to a regular scene transform node. The
// engine stores COOKED BYTES (the schema's value-block layout — no
// reflection by design); the schema LAYOUT rides the per-pak schema
// registry blob and the GENERATED project::types PODs own the
// type-safe decode ("compile types; cook values"). Inline payload:
// the value block is a node-local definition, exactly like the audio
// source. At most ONE schema association per node (Set replaces).
struct SchemaAssocRow {
    ::tour::NodeId node = 0;
    uint32_t schemaId = 0;       // the STABLE schema id (the pak's registry)
    std::vector<uint8_t> values; // the cooked value block
};

// The row contract for the future pak chunks (Epoch 7): every row is
// trivially copyable with a static layout — the writer/reader pair
// pins field order + widths explicitly, and these asserts prove the
// compiler layout stays the plain data the disk format assumes.
static_assert(std::is_trivially_copyable_v<MeshRow> && sizeof(MeshRow) == 8);
static_assert(std::is_trivially_copyable_v<MaterialRow> && sizeof(MaterialRow) == 8);
static_assert(std::is_trivially_copyable_v<LightRow> && sizeof(LightRow) == 8);
static_assert(std::is_trivially_copyable_v<CameraRow> && sizeof(CameraRow) == 8);
static_assert(std::is_trivially_copyable_v<DecalRow> && sizeof(DecalRow) == 8);
// (The inline-payload rows are intentionally NOT trivially copyable —
// their payloads own strings. The triviality contract is the
// indirection rows', which the pak writes as literal row arrays.)

// All authored association tables. One vector per kind; rows are
// unordered (node order is a COOK-time property, see the header).
// Each kind is its own explicit member + row type (the xForNode
// migration landed kind-by-kind across the epochs; every kind is
// present now).
struct SceneTables {
    std::vector<MeshRow> meshes;
    std::vector<MaterialRow> materials;
    std::vector<LightRow> lights;
    std::vector<CameraRow> cameras;
    std::vector<DecalRow> decals;
    std::vector<GiVolumeRow> giVolumes;
    std::vector<CubemapRow> cubemaps;
    std::vector<ExportRow> exports;
    std::vector<EnvRow> envs;
    std::vector<EnvVolumeRow> envVolumes;
    std::vector<AudioSourceRow> audioSources;
    std::vector<AudioRoomRow> audioRooms;
    std::vector<TriggerVolumeRow> triggerVolumes;
    std::vector<PhysicsBodyRow> physicsBodies;
    std::vector<SchemaAssocRow> schemaAssocs;
};

// Derived per-node index over SceneTables — resized to the node count,
// one entry per table kind (InvalidRow = the node has no row of that
// kind). NEVER serialized, never a source of truth: RebuildNodeRows
// reconstructs it from the tables alone. `body` is the physics-body
// association (PhysicsBodyRow).
struct NodeRows {
    RowId mesh = InvalidRow;
    RowId material = InvalidRow;
    RowId light = InvalidRow;
    RowId camera = InvalidRow;
    RowId decal = InvalidRow;
    RowId giVolume = InvalidRow;
    RowId cubemap = InvalidRow;
    RowId exportSettings = InvalidRow;
    RowId env = InvalidRow;
    RowId envVolume = InvalidRow;
    RowId audioSource = InvalidRow;
    RowId audioRoom = InvalidRow;
    RowId triggerVolume = InvalidRow;
    RowId schemaAssoc = InvalidRow;
    RowId body = InvalidRow; // physics body association
};

// Dense per-node IDENTITY metadata (Epoch 5: replaced nameForNode +
// uuidForNode). Names are near-universal and uuids are node identity,
// not associations — a dense array indexed by node (like the flag
// tables), NOT an optional table. `name` indexes TransformHierarchy::nodeNames
// (UINT32_MAX = unnamed); `uuid` is the 32-hex tour UUID ("" = none).
// NOT trivially copyable (uuid owns a string); the cooked META chunk
// (Epoch 7) serializes it field-wise.
struct NodeMetadata {
    uint32_t name = 0xFFFFFFFFu;
    std::string uuid;
    // Per-instance direct-light receiving channels (not a mesh/material property).
    uint32_t lightLayerMask = 0xffffffffu;
};

// ---- handwritten maintenance (no FindRow<T> — one explicit set per
// kind; the duplication is the design, see the header) ----

// Full rebuild of scene.rowsForNode from scene.tables (also resizes it
// to the current node count). Call after direct table manipulation;
// the Set/Remove mutators below keep the index correct incrementally.
void RebuildNodeRows(TransformHierarchy& scene);

// Row access. Null when the node has no row of that kind (or the node
// is out of range).
MeshRow* FindMesh(TransformHierarchy& scene, ::tour::NodeId node);
const MeshRow* FindMesh(const TransformHierarchy& scene, ::tour::NodeId node);
MaterialRow* FindMaterial(TransformHierarchy& scene, ::tour::NodeId node);
const MaterialRow* FindMaterial(const TransformHierarchy& scene, ::tour::NodeId node);
LightRow* FindLight(TransformHierarchy& scene, ::tour::NodeId node);
const LightRow* FindLight(const TransformHierarchy& scene, ::tour::NodeId node);
CameraRow* FindCamera(TransformHierarchy& scene, ::tour::NodeId node);
const CameraRow* FindCamera(const TransformHierarchy& scene, ::tour::NodeId node);
DecalRow* FindDecal(TransformHierarchy& scene, ::tour::NodeId node);
const DecalRow* FindDecal(const TransformHierarchy& scene, ::tour::NodeId node);
GiVolumeRow* FindGiVolume(TransformHierarchy& scene, ::tour::NodeId node);
const GiVolumeRow* FindGiVolume(const TransformHierarchy& scene, ::tour::NodeId node);
CubemapRow* FindCubemap(TransformHierarchy& scene, ::tour::NodeId node);
const CubemapRow* FindCubemap(const TransformHierarchy& scene, ::tour::NodeId node);
ExportRow* FindExport(TransformHierarchy& scene, ::tour::NodeId node);
const ExportRow* FindExport(const TransformHierarchy& scene, ::tour::NodeId node);
EnvRow* FindEnv(TransformHierarchy& scene, ::tour::NodeId node);
const EnvRow* FindEnv(const TransformHierarchy& scene, ::tour::NodeId node);
EnvVolumeRow* FindEnvVolume(TransformHierarchy& scene, ::tour::NodeId node);
const EnvVolumeRow* FindEnvVolume(const TransformHierarchy& scene, ::tour::NodeId node);
AudioSourceRow* FindAudioSource(TransformHierarchy& scene, ::tour::NodeId node);
const AudioSourceRow* FindAudioSource(const TransformHierarchy& scene, ::tour::NodeId node);
AudioRoomRow* FindAudioRoom(TransformHierarchy& scene, ::tour::NodeId node);
PhysicsBodyRow* FindPhysicsBody(TransformHierarchy& scene, ::tour::NodeId node);
const PhysicsBodyRow* FindPhysicsBody(const TransformHierarchy& scene, ::tour::NodeId node);
TriggerVolumeRow* FindTriggerVolume(TransformHierarchy& scene, ::tour::NodeId node);
const TriggerVolumeRow* FindTriggerVolume(const TransformHierarchy& scene, ::tour::NodeId node);
const AudioRoomRow* FindAudioRoom(const TransformHierarchy& scene, ::tour::NodeId node);
SchemaAssocRow* FindSchemaAssoc(TransformHierarchy& scene, ::tour::NodeId node);
const SchemaAssocRow* FindSchemaAssoc(const TransformHierarchy& scene, ::tour::NodeId node);

// Association mutators. At most one row per node per kind: Set REPLACES
// the existing row (duplicate rejection with replacement semantics).
// Returns false when the node index is invalid (>= node count); a Set
// on a valid node always succeeds.
bool SetMesh(TransformHierarchy& scene, ::tour::NodeId node, uint32_t mesh);
bool SetMaterial(TransformHierarchy& scene, ::tour::NodeId node, uint32_t material);
bool SetLight(TransformHierarchy& scene, ::tour::NodeId node, uint32_t light);
bool SetCamera(TransformHierarchy& scene, ::tour::NodeId node, uint32_t camera);
bool SetDecal(TransformHierarchy& scene, ::tour::NodeId node, uint32_t decal);
bool SetGiVolume(TransformHierarchy& scene, ::tour::NodeId node, const ::tour::SceneGiVolume& volume);
bool SetCubemap(TransformHierarchy& scene, ::tour::NodeId node, const ::tour::SceneCubemap& cubemap);
bool SetExport(TransformHierarchy& scene, ::tour::NodeId node, const ::tour::SceneExportSettings& settings);
bool SetEnv(TransformHierarchy& scene, ::tour::NodeId node, const SceneEnv& environment);
bool SetEnvVolume(TransformHierarchy& scene, ::tour::NodeId node, const ::tour::EnvVolume& volume);
bool SetAudioSource(TransformHierarchy& scene, ::tour::NodeId node, const ::tour::SceneAudioSource& source);
bool SetAudioRoom(TransformHierarchy& scene, ::tour::NodeId node, const SceneAudioRoom& room);
bool SetPhysicsBody(TransformHierarchy& scene, ::tour::NodeId node, const ScenePhysicsBody& body);
bool SetTriggerVolume(TransformHierarchy& scene, ::tour::NodeId node, const SceneTriggerVolume& trigger);
// The schema association (node_schema.h): the cooked value block is
// stored verbatim — the schema id names the layout (the pak's
// registry); `values` may be empty (defaults decode at read time).
bool SetSchemaAssoc(TransformHierarchy& scene,
                    ::tour::NodeId node,
                    uint32_t schemaId,
                    std::vector<uint8_t> values);

// Removes the node's row of that kind (swap-and-pop + lookup repair).
// Returns whether a row existed.
bool RemoveMesh(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveMaterial(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveLight(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveCamera(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveDecal(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveGiVolume(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveCubemap(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveExport(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveEnv(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveEnvVolume(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveAudioSource(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveAudioRoom(TransformHierarchy& scene, ::tour::NodeId node);
bool RemovePhysicsBody(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveTriggerVolume(TransformHierarchy& scene, ::tour::NodeId node);
bool RemoveSchemaAssoc(TransformHierarchy& scene, ::tour::NodeId node);

// ---- dense node metadata (name/uuid; see NodeMetadata) ----
// Grows scene.metadata to the node count on demand (addNode does not
// touch it — same lazy contract as rowsForNode).
void EnsureNodeMetadata(TransformHierarchy& scene);
// Name access (index into TransformHierarchy::nodeNames; UINT32_MAX = unnamed).
uint32_t GetNodeNameIndex(const TransformHierarchy& scene, ::tour::NodeId node);
void SetNodeNameIndex(TransformHierarchy& scene, ::tour::NodeId node, uint32_t nameIndex);
// Uuid access ("" = none).
const std::string& GetNodeUuid(const TransformHierarchy& scene, ::tour::NodeId node);
void SetNodeUuidRaw(TransformHierarchy& scene, ::tour::NodeId node, const std::string& uuid);

// Drops EVERY row the node holds (all kinds at once — the node-
// deletion hook the editor/tour paths adopt). Returns
// whether anything was removed.
bool RemoveNodeRows(TransformHierarchy& scene, ::tour::NodeId node);

} // namespace tour

// GLOBAL compat aliases (the migration bridge - retire with the call
// sites; the boundary scanner guards against NEW globals, these are
// the tracked pre-existing set).
using RowId = tour::RowId;
using tour::CubemapRow;
using tour::EnsureNodeMetadata;
using tour::FindAudioSource;
using tour::FindCamera;
using tour::FindCubemap;
using tour::FindDecal;
using tour::FindEnv;
using tour::FindEnvVolume;
using tour::FindExport;
using tour::FindGiVolume;
using tour::FindLight;
using tour::FindMaterial;
using tour::FindMesh;
using tour::FindSchemaAssoc;
using tour::GetNodeNameIndex;
using tour::GetNodeUuid;
using tour::InvalidRow;
using tour::NodeMetadata;
using tour::RebuildNodeRows;
using tour::RemoveAudioSource;
using tour::RemoveCamera;
using tour::RemoveCubemap;
using tour::RemoveDecal;
using tour::RemoveEnv;
using tour::RemoveEnvVolume;
using tour::RemoveExport;
using tour::RemoveGiVolume;
using tour::RemoveLight;
using tour::RemoveMaterial;
using tour::RemoveMesh;
using tour::RemoveNodeRows;
using tour::RemoveSchemaAssoc;
using tour::SetAudioSource;
using tour::SetCamera;
using tour::SetCubemap;
using tour::SetDecal;
using tour::SetEnv;
using tour::SetEnvVolume;
using tour::SetExport;
using tour::SetGiVolume;
using tour::SetLight;
using tour::SetMaterial;
using tour::SetMesh;
using tour::SetNodeNameIndex;
using tour::SetNodeUuidRaw;
using tour::SetSchemaAssoc;
