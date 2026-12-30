// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "editor_group_stroke.h"
#include "scene_terrain.h"
#include <Engine/Placement/brush_tip.h>
// Editor CRUD command stack (Maya-style): every scene edit is a command
// with an exact inverse, giving unlimited undo/redo. The stack IS the
// document: saving writes commands[0..cursor] to the .tour ASCII file
// (cluster-space ids), loading replays a .tour into the stack.
//
// World-space ids drive the live viewport; cluster-space ids (stable across
// the deterministic import) go into the file. Translation happens at the
// save/load boundary only.

#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

// ::tour::SceneAudioSource (the ::tour::AudioSourceRow inline payload — the Delete
// capture + the duplication source need the full authored value here).
#include <Engine/Asset/tour.h>
#include <Engine/Camera/physical_camera.h>
#include <Engine/Scene/scene_payloads.h>

namespace editor {

enum class EditVerb : uint8_t {
    Rename,
    TransformGesture, // one history step, expanded into ordinary TRS verbs on save
    Translate,
    Rotate, // degrees XYZ (inspector convention)
    Scale,
    AssignMaterial, // world material index
    SetMatAttr,     // shared material value
    SetNoLightmap,
    SetLightmap,              // bake opt-in (default off; meshes opt in deliberately)
    SetDitherCloseup,         // subtree dither on camera closeup
    SetVisibility,            // Clarisse-style self hidden flag (hierarchical effect)
    SetCastsVolumetricShadow, // the coarse fog-tile caster mark (self
                              // flag, see ::tour::TransformHierarchy::castsVolumetricShadow)
    SetIgnoreSdfBake,         // SELF flag (per mesh node): exclude the node's mesh
                              // from the static-SDF sidecar bake
    SetStatic,                // static-subtree ROOT mark (frozen transforms,
                              // mega-mesh collapse eligibility; whole tree)
    Parent,                   // world parent id
    CreateLight,              // append a light node (world); params below. c.node =
                              // CREATED world id once forward-executed (UINT32_MAX
                              // before); c.node2 = parent world id
    CreateTerrain,            // append a procedural terrain GROUP node + tilesX*tilesZ
                              // tile mesh nodes (world). Group params ride vec4/number
                              // (tour-shaped, immutable after creation): vec4 = (size
                              // [m], res, height[m], freq[1/m]), number = noise seed;
                              // node2 = tilesX | (tilesZ << 16). c.node = CREATED
                              // group world id once forward-executed; material = world
                              // material idx; afterVec = local position (group origin
                              // corner); afterText = name. Post-creation edits address
                              // it via tour kCreateTerrainRefBase (CreatedTerrainIndex).
    TerrainPaint,             // One drag on a procedural group (groupStroke)
                              // or the bound scene (landscapePatch).
    SetLightAttr,             // light property edit; c.node = light node (world),
                              // lightAttr selects the channel (see below)
    Delete,                   // remove an editor node from the LIVE scene (Maya
                              // delete): mesh/material/light links and draw entries
                              // drop so nothing draws, picks, bakes or cooks it;
                              // the node id joins the deleted set (outliner filters
                              // it). NO hiding and NO renumbering — pool resources
                              // are never reclaimed, only the links; undo restores
                              // the exact prior state. c.node = deleted node (a
                              // terrain GROUP cascades over its tiles); the light's
                              // world index rides number; per-node map links ride
                              // delNodeMaps; tile draw entries ride delDrawItems
                              // (packed quintuples). Tour: cluster-backed nodes
                              // persist as Verb::Delete; editor-created nodes are
                              // dropped via the creates' live-state emission.
    CreateTransform,          // append a plain transform node (world): no mesh,
                              // no light, no pool entry — a Maya group locator.
                              // c.node = CREATED world id once forward-executed
                              // (UINT32_MAX before); c.node2 = parent world id;
                              // afterText = name; afterVec = local position;
                              // vec4 = local rotation degrees; svec = local scale
                              // (glm::vec3, new EditCmd field). The reference
                              // system uses these as displacement placeholders
                              // (see editor_references.cpp): no other authoring
                              // creates them today.
    CreateGiVolume,           // append a GI volume node (world): a DAG
                              // transform (translate = box center, scale = full
                              // extents, axis-aligned — rotation ignored) + a
                              // node-local ::tour::SceneGiVolume definition (m_giVolumeForNode).
                              // c.node = CREATED world id once forward-executed
                              // (UINT32_MAX before); c.node2 = parent world id;
                              // afterText = name; afterVec = local position;
                              // svec = local size; priority/spacing/fades below.
                              // Post-creation edits ride SetGiVolumeAttr (like
                              // lights: translate/rotate/scale/rename lower to
                              // position/rotation/size/name channels).
    AttachTriggerVolume,      // attach a trigger to the selected volume
    RemoveTriggerVolumeVerb,  // detach trigger, retain volume
    SetTriggerVolumeAttr,     // enabled, once or tag
    AttachPhysicsBody,
    RemovePhysicsBodyVerb,
    SetPhysicsBodyAttr,
    AttachGiVolume,       // add a default GI component to a transform
    RemoveGiVolumeVerb,   // detach GI, retain node and any other components
    SetGiVolumeAttr,      // GI volume property edit; c.node = GI volume node
                          // (world), giVolumeAttr selects the channel (see below).
    CreateCubemap,        // append a cubemap capture node (world): a pinned
                          // specular probe position + node-local ::tour::SceneCubemap
                          // definition (m_cubemapForNode). c.node = CREATED
                          // world id once forward-executed (UINT32_MAX
                          // before); c.node2 = parent world id; afterText =
                          // name; afterVec = local position; number = radius.
    SetCubemapAttr,       // cubemap capture edit; c.node = capture node
                          // (world), cubemapAttr selects the channel
                          // ("position","radius","name").
    CreateCamera,         // append a camera node (world): DAG transform +
                          // lens definition in the primary cluster's cameras
                          // pool (world cameraLocations). c.node = CREATED
                          // world id once forward-executed (UINT32_MAX
                          // before); c.node2 = parent world id; afterText =
                          // name; afterVec = local position; camRot = local
                          // rotation degrees; camProjection 0/1, camFovY,
                          // camNear, camFar, camOrthoHalfH = lens.
    SetCamAttr,           // camera property edit; c.node = camera node (world),
                          // camAttr selects the channel (see below).
    CreateAudioSource,    // append an audio-source node (world): a plain
                          // DAG transform (translate = the emitter pose; the
                          // audio manager resolves the node's GLOBAL
                          // transform at use, so parenting applies like
                          // meshes) + a node-local ::tour::SceneAudioSource payload
                          // in scene.tables.audioSources (the ::tour::EnvVolumeRow
                          // inline-payload pattern — NO pool entry). c.node
                          // = CREATED world id once forward-executed
                          // (UINT32_MAX before); c.node2 = parent world id;
                          // afterText = name; afterVec = local position;
                          // audioDupFrom = a live node whose payload
                          // DuplicateSelection copies (UINT32_MAX = the
                          // default payload). Post-creation edits ride
                          // SetAudioAttr/AddAudioSound/RemoveAudioSound
                          // (kCreateAudioSourceRefBase addressing).
    SetAudioAttr,         // audio-source property edit; c.node = the audio
                          // node (world), audioAttr selects the channel (see
                          // below).
    AddAudioSound,        // sound-slot UPSERT (by slot NAME — the stable
                          // identifier, reordering never breaks it): c.node =
                          // the audio node (world); afterText = slot name;
                          // number = gain; afterFlag = loop. The replaced
                          // slot's before-state rides beforeText/beforeNum/
                          // beforeFlag (see audioSlotHad below).
    RemoveAudioSound,     // sound-slot removal: c.node = the audio node
                          // (world); afterText = the slot name. The removed
                          // slot's value rides beforeText/beforeNum/
                          // beforeFlag — undo re-adds it EXACTLY.
    CreateAudioRoom,      // append an audio-room node (world): a DAG
                          // transform (translate + FULL-extent scale - the
                          // givolume placement convention; the room SHAPE
                          // is the node transform, spatial_volume.h decodes
                          // it at the listener) + a node-local SceneAudioRoom
                          // payload in scene.tables.audioRooms. c.node =
                          // CREATED world id once forward-executed
                          // (UINT32_MAX before); c.node2 = parent world id;
                          // afterText = name; afterVec = local position;
                          // svec = full extents; roomDupFrom = a live node
                          // whose payload DuplicateSelection copies
                          // (UINT32_MAX = the default payload). Post-creation
                          // edits ride SetAudioRoomAttr
                          // (kCreateAudioRoomRefBase addressing).
    AttachAudioRoom,      // drop a DEFAULT AudioRoomRow on an EXISTING node
                          // (the inspector "Enable" path): c.node = the
                          // target (world). Idempotent; the before-row rides
                          // beforeRoom for exact undo.
    RemoveAudioRoomVerb,  // drop the AudioRoomRow from a node (the
                          // "Disable" path - the node + any GI row stay):
                          // c.node = the target (world); the before-row
                          // rides beforeRoom.
    SetAudioRoomAttr,     // audio-room property edit; c.node = the room's
                          // NODE (world), roomAttr selects the channel (see
                          // below); scalars ride number, bools ride
                          // afterFlag, the shape triples ride vec4, name
                          // rides afterText.
    CreateExportSettings, // append the scene's WorldSettings-style
                          // EXPORT CONFIG node (world): a DAG transform node
                          // (identity; no shape) + a node-local
                          // ::tour::SceneExportSettings payload in
                          // scene.exportForNode. The AUTO-SEED singleton (one
                          // per scene; not on the Create menu). c.node =
                          // CREATED world id once forward-executed
                          // (UINT32_MAX before); c.node2 = parent world id;
                          // afterText = name.
    SetExportAttr,        // exportSettings payload edit; c.node = the
                          // exportSettings node (world), exportAttr selects
                          // the ::tour::SceneExportSettings field (see below); value
                          // rides number (scalars) / afterFlag (bools) /
                          // afterText (strings).
    SetVertexColors,      // beforeText and afterText hold topology-keyed RGBA8 streams.
    Count
};

// Shared by every authoring frontend. Expanded edits require other document
// operations. Only explicit Transient entries may disappear unconditionally.
enum class EditPersistence : uint8_t { Required, Expanded, Transient, Invalid };

struct EditDescription {
    EditVerb verb;
    const char* label;
    EditPersistence persistence = EditPersistence::Invalid;
    bool createsNode = false;
};

inline constexpr EditDescription editDescriptions[] = {
    {EditVerb::Rename, "rename", EditPersistence::Required},
    {EditVerb::TransformGesture, "transform selection", EditPersistence::Expanded},
    {EditVerb::Translate, "move", EditPersistence::Required},
    {EditVerb::Rotate, "rotate", EditPersistence::Required},
    {EditVerb::Scale, "scale", EditPersistence::Required},
    {EditVerb::AssignMaterial, "assign material", EditPersistence::Required},
    {EditVerb::SetMatAttr, "material edit", EditPersistence::Required},
    {EditVerb::SetNoLightmap, "lightmap exclusion", EditPersistence::Required},
    {EditVerb::SetLightmap, "lightmap baking", EditPersistence::Required},
    {EditVerb::SetDitherCloseup, "dither flag", EditPersistence::Required},
    {EditVerb::SetVisibility, "visibility", EditPersistence::Required},
    {EditVerb::SetCastsVolumetricShadow, "volumetric caster mark", EditPersistence::Required},
    {EditVerb::SetIgnoreSdfBake, "SDF baking", EditPersistence::Required},
    {EditVerb::SetStatic, "static mark", EditPersistence::Required},
    {EditVerb::Parent, "reparent", EditPersistence::Required},
    {EditVerb::CreateLight, "create light", EditPersistence::Required, true},
    {EditVerb::CreateTerrain, "create terrain", EditPersistence::Required, true},
    {EditVerb::TerrainPaint, "terrain paint", EditPersistence::Required},
    {EditVerb::SetLightAttr, "light edit", EditPersistence::Required},
    {EditVerb::Delete, "delete", EditPersistence::Required},
    {EditVerb::CreateTransform, "create transform", EditPersistence::Required, true},
    {EditVerb::CreateGiVolume, "create GI volume", EditPersistence::Required, true},
    {EditVerb::AttachTriggerVolume, "enable trigger volume", EditPersistence::Required},
    {EditVerb::RemoveTriggerVolumeVerb, "disable trigger volume", EditPersistence::Required},
    {EditVerb::SetTriggerVolumeAttr, "trigger volume edit", EditPersistence::Required},
    {EditVerb::AttachPhysicsBody, "enable physics body", EditPersistence::Required},
    {EditVerb::RemovePhysicsBodyVerb, "disable physics body", EditPersistence::Required},
    {EditVerb::SetPhysicsBodyAttr, "physics body edit", EditPersistence::Required},
    {EditVerb::AttachGiVolume, "enable GI volume", EditPersistence::Required},
    {EditVerb::RemoveGiVolumeVerb, "disable GI volume", EditPersistence::Required},
    {EditVerb::SetGiVolumeAttr, "GI volume edit", EditPersistence::Required},
    {EditVerb::CreateCubemap, "create cubemap", EditPersistence::Required, true},
    {EditVerb::SetCubemapAttr, "cubemap edit", EditPersistence::Required},
    {EditVerb::CreateCamera, "create camera", EditPersistence::Required, true},
    {EditVerb::SetCamAttr, "camera edit", EditPersistence::Required},
    {EditVerb::CreateAudioSource, "create audio source", EditPersistence::Required, true},
    {EditVerb::SetAudioAttr, "audio edit", EditPersistence::Required},
    {EditVerb::AddAudioSound, "add sound", EditPersistence::Required},
    {EditVerb::RemoveAudioSound, "remove sound", EditPersistence::Required},
    {EditVerb::CreateAudioRoom, "create audio room", EditPersistence::Required, true},
    {EditVerb::AttachAudioRoom, "enable audio room", EditPersistence::Required},
    {EditVerb::RemoveAudioRoomVerb, "disable audio room", EditPersistence::Required},
    {EditVerb::SetAudioRoomAttr, "audio room edit", EditPersistence::Required},
    {EditVerb::CreateExportSettings, "create exportSettings", EditPersistence::Required, true},
    {EditVerb::SetExportAttr, "export setting", EditPersistence::Required},
    {EditVerb::SetVertexColors, "paint vertex colours", EditPersistence::Required},
};
static_assert(
    [] {
        if (std::size(editDescriptions) != static_cast<size_t>(EditVerb::Count))
            return false;
        for (size_t i = 0; i < std::size(editDescriptions); ++i) {
            const auto& d = editDescriptions[i];
            if (static_cast<size_t>(d.verb) != i || !d.label[0] ||
                d.persistence == EditPersistence::Invalid)
                return false;
        }
        return true;
    }(),
    "Give every edit verb a label and an explicit persistence policy, in enum order");

constexpr EditDescription DescribeEdit(EditVerb verb) {
    return verb < EditVerb::Count ? editDescriptions[static_cast<size_t>(verb)]
                                  : EditDescription{verb, "unknown edit", EditPersistence::Invalid};
}

struct TransformChange {
    uint32_t node;
    glm::mat4 before, after;
};

struct HierarchyGesture;

struct EditCmd {
    EditVerb verb = EditVerb::Rename;
    uint32_t node = UINT32_MAX;     // world node
    uint32_t node2 = UINT32_MAX;    // Parent: new parent (world);
                                    // CreateLight: parent (world)
    uint32_t material = UINT32_MAX; // AssignMaterial: new mat (world idx)
    // SetMatAttr target + value:
    uint32_t matWorld = UINT32_MAX;
    std::string attr;
    glm::vec4 vec4{0.0f};
    double number = 0.0;
    // After-state (transforms as triple; rename text):
    std::string afterText;
    glm::vec3 afterVec{0.0f};
    // CreateTransform local rotation (degrees) + scale. Also reused by
    // ... nothing else: dedicated so transform creates stay exact.
    glm::vec3 svec{1.0f, 1.0f, 1.0f};
    // A transform owns its components across undo/redo and node renumbering.
    bool transformRoot = false;
    std::vector<tour::Command> transformComponents;
    void ReadTransformCreate(const tour::Command& create, uint32_t parent) {
        verb = EditVerb::CreateTransform;
        node = UINT32_MAX;
        transformRoot = create.flag;
        node2 = parent;
        afterText = create.text;
        afterVec = create.vec;
        vec4 = create.vec4;
        svec = create.svec;
    }
    int TransformParent(uint32_t fallback, size_t count) const {
        if (transformRoot)
            return -1;
        const auto parent = node2 < count ? node2 : fallback;
        return parent == UINT32_MAX ? -1 : int(parent);
    }
    static void WriteTransformParent(tour::Command& out,
                                     int liveParent,
                                     uint32_t clusterParent,
                                     const std::string& ref) {
        out.verb = tour::Verb::CreateTransform;
        out.flag = liveParent < 0;
        out.node = out.flag ? 0 : clusterParent;
        out.parentRef = out.flag ? "" : ref;
    }
    void EmitTransformComponents(tour::Doc& doc,
                                 uint32_t ordinal,
                                 const tour::TransformHierarchy* scene = nullptr) const {
        for (auto component : transformComponents) {
            if (scene && component.verb == tour::Verb::SetEnvVolume) {
                const auto* volume = FindEnvVolume(*scene, node);
                const auto* row = FindEnv(*scene, node);
                if (!volume || !row)
                    continue;
                const auto& env = row->environment;
                auto& fields = component.schemaFields;
                const bool full = fields.size() == 14;
                fields = {
                    volume->volume.priority, volume->volume.blendRadius, env.volumetricDensity};
                if (full)
                    fields.insert(fields.end(),
                                  {env.skyColor.r,
                                   env.skyColor.g,
                                   env.skyColor.b,
                                   env.skyIntensity,
                                   env.fogColor.r,
                                   env.fogColor.g,
                                   env.fogColor.b,
                                   env.fogDensity,
                                   env.volumetrics,
                                   env.volumetricHeightBase,
                                   env.volumetricHeightFalloff});
            }
            component.node = tour::kCreateTransformRefBase | ordinal;
            doc.commands.push_back(std::move(component));
        }
    }
    // Before-state (exact inverse):
    std::string beforeText;
    glm::mat4 beforeMat{1.0f}; // transforms: full local matrix
    glm::vec4 beforeVec4{0.0f};
    double beforeNum = 0.0;
    bool beforeFlag = false, afterFlag = false;
    bool beforeExclusion = false;         // exact undo of enabling a legacy-excluded lightmap
    uint32_t beforeMaterial = UINT32_MAX; // AssignMaterial undo (world idx)
    uint32_t beforeParent = UINT32_MAX;   // Parent undo (world id)
    // CreateLight payload (live-world domain: type 1 = point, 2 = spot;
    // cone angles in DEGREES, editor convention; position in afterVec;
    // name in afterText; parent in node2):
    std::string lightUuid; // identity for fixture recipes on created lights
    uint32_t lightType = 0;
    glm::vec3 lightColor{1.0f, 1.0f, 1.0f};
    float lightIntensity = 0.0f;
    float lightRange = 0.0f; // 0 = infinite
    float lightInnerDeg = 0.0f;
    float lightOuterDeg = 0.0f;
    bool lightStatic = false; // bake-only (kSceneLightFlag_Static)
    bool lightShadow = false; // cast-shadow request (spot tile / point cube faces)
    // SetLightAttr channel ("color","intensity","range","inner","outer",
    // "static","shadow","name"). Value rides vec4 (color) / number
    // (scalars, degrees for cones) / afterFlag (static/shadow) /
    // afterText (name); before-state rides beforeVec4 / beforeNum /
    // beforeFlag / beforeText.
    std::string lightAttr;
    // CreateGiVolume payload (live-world domain; box center in
    // afterVec, full-extents size in svec, name in afterText,
    // parent in node2):
    uint32_t giVolumePriority = 0; // higher = composited later = wins
    float giVolumeSpacing = 0.5f;  // dense probe grid spacing (m)
    // Kept solely to parse historical .tour commands / editor undo data.
    // Newly authored GI hulls ignore these fade values.
    float giVolumeInsideFade = 0.0f;
    float giVolumeOutsideFade = 0.0f;
    // SetGiVolumeAttr channel ("priority","spacing","inside","outside",
    // "position","rotation","size","name"). Value rides number
    // (scalars) / vec4 (triples: position, rotation-deg, size) /
    // afterText (name); before-state rides beforeNum / beforeVec4 /
    // beforeText.
    std::string giVolumeAttr;
    std::string triggerVolumeAttr;
    std::string physicsAttr;
    bool beforePhysicsBody = false;
    tour::ScenePhysicsBody beforePhysics{};
    bool beforeTriggerVolume = false;
    tour::SceneTriggerVolume beforeTrigger{};
    bool beforeGiVolume = false;
    ::tour::SceneGiVolume beforeGi{};
    // CreateCubemap payload (live-world domain; pinned probe position
    // in afterVec, name in afterText, parent in node2):
    float cubemapRadius = 1.5f; // influence radius (m), fade = r/2
    // SetCubemapAttr channel ("position","radius","name"). Value rides
    // number (radius) / vec4 (position triple) / afterText (name);
    // before-state rides beforeNum / beforeVec4 / beforeText.
    std::string cubemapAttr;
    // CreateCamera payload (live-world domain; pose in afterVec/camRot,
    // name in afterText, parent in node2):
    glm::vec3 camRot{0.0f};     // local rotation degrees (editor convention)
    uint32_t camProjection = 0; // 0 = perspective, 1 = orthographic
    tour::PhysicalCamera camLens;
    float camFovY = 50.0f; // perspective vertical fov (deg)
    float camNear = 0.1f;
    float camFar = 1000.0f;
    float camOrthoHalfH = 10.0f; // ortho half-height (m)
    // SetCamAttr channel ("projection","fovY","orthoHalfH","near",
    // "far","name","position","rotation"). Value rides number (scalars,
    // projection 0/1) / vec4 (position/rotation triples, degrees for
    // rotation) / afterText (name); before-state rides beforeNum /
    // beforeVec4 / beforeText.
    std::string camAttr;
    // SetAudioAttr channel ("volume","spatial","playOnLoad",
    // "minDistance","maxDistance","name","position"). Value rides
    // number (scalars) / afterFlag (spatial/playOnLoad) / afterText
    // (name — the NODE's; the payload carries none) / vec4 (the
    // position triple); before-state rides beforeNum / beforeFlag /
    // beforeText / beforeVec4.
    std::string audioAttr;
    // Sound-slot channels (AddAudioSound/RemoveAudioSound): afterText
    // = the SLOT name (the stable identifier), audioPath = the asset
    // path (the tour's -source), number = gain, afterFlag = loop. The
    // exact-inverse before-state of the REPLACED/REMOVED slot rides
    // beforeText (assetPath), beforeNum (gain), beforeFlag (loop) +
    // audioSlotHad (true = a slot of that name existed — undo restores
    // the captured value; false = the add CREATED it, so undo REMOVES
    // it. RemoveAudioSound reuses the flag: true = a slot was erased).
    std::string audioPath;
    bool audioSlotHad = false;
    // (audioSlotHad is captured on EVERY forward execution — idempotent
    // under undo/redo: LIFO discipline guarantees the live state is
    // back to pre-command whenever forward re-runs, so the re-capture
    // reads the same values.)
    // CreateAudioSource duplication source (DuplicateSelection): when
    // != UINT32_MAX, ExecCreateAudioSource copies that node's LIVE
    // ::tour::SceneAudioSource payload instead of planting the default — the
    // camera-duplicate precedent, minus the pool (the payload is
    // inline, so the copy IS the whole lens-equivalent).
    uint32_t audioDupFrom = UINT32_MAX;
    // Delete payload: the audio-source payload's presence + captured
    // value (the row drops with every other link; undo restores it
    // EXACTLY — the camera/cubemap capture precedent, minus the pool
    // index since there is none).
    bool beforeAudioSource = false;
    ::tour::SceneAudioSource beforeAudio{};
    // SetAudioRoomAttr channel ("enabled","priority","insideFade",
    // "outsideFade","wet","rt60","damping","transitionSeconds","name",
    // "position","rotation","size"). Value rides number (scalars) /
    // afterFlag (enabled) / afterText (name) / vec4 (the shape
    // triples, degrees for rotation, FULL extents for size);
    // before-state rides beforeNum / beforeFlag / beforeText /
    // beforeVec4.
    std::string roomAttr;
    // CreateAudioRoom duplication source (DuplicateSelection): when
    // != UINT32_MAX, ExecCreateAudioRoom copies that node's LIVE
    // SceneAudioRoom payload instead of planting the default.
    uint32_t roomDupFrom = UINT32_MAX;
    // Attach/Remove/Delete payload: the room row's presence + captured
    // value (undo restores it EXACTLY; a node carries at most one).
    bool beforeAudioRoom = false;
    tour::SceneAudioRoom beforeRoom{};
    // SetExportAttr channel — a ::tour::SceneExportSettings field name
    // ("meshopt","lods","lodRatios","lodError","lightmap",
    // "lmMetersPerTexel","lmLobes","lmAtlasWidth","lmRays",
    // "lmProxyRes","lmExcludeSmall","lmExcludeKw","cubemap",
    // "cubemapSize","cubemapRays","cubemapOctree","cubemapOctreeMax",
    // "cubemapOctreeMin","cubemapOctreeDepth","cubemapExtraRadius",
    // "meshlets","meshletMaxVerts","meshletMaxTris",
    // "meshletConeWeight","giVolumes","giWorld","autoKtx","ignoreVfs").
    // ("giWorld" is RETIRED — the .sggi octree bake is gone; the token
    // stays TOLERATED on the parse side so old tours load, but the
    // editor no longer authors it and ApplyExportAttr ignores it.)
    // Value rides number (scalars) / afterFlag (bools) / afterText
    // (strings); before-state rides beforeNum / beforeFlag /
    // beforeText.
    std::string exportAttr;
    // Scene assets keep sparse height changes. Created terrain groups
    // keep the ordered procedural stamps for the next scene save.
    std::vector<TerrainChange> landscapePatch;
    brush::GroupStroke groupStroke;
    bool undoExpired = false;
    // Delete payload: per-node scene-map links captured at first forward
    // execution — (node, hasMesh, mesh, hasMat, mat) quintuples (hasMesh/
    // hasMat 0/1; erased links read 0). Restored exactly by undo.
    std::vector<uint32_t> delNodeMaps;
    // Delete payload: cubemap capture def presence (radius in
    // beforeNum) — the GI-volume def uses beforeFlag/beforeVec4; a node
    // carries at most one of the two kinds.
    bool beforeCubemap = false;
    // Delete payload: camera def presence (world camera index in
    // beforeCamIdx); the pool entry stays alive like lights (links
    // only — restored exactly by undo).
    bool beforeCamera = false;
    double beforeCamIdx = -1.0;
    // Delete payload: captured tile draw entries as packed quintuples
    // (position, node, mesh, material, flags) — recorded at first
    // forward execution, reused by redos, restored exactly by undo.
    std::vector<uint32_t> delDrawItems;
    std::shared_ptr<HierarchyGesture> hierarchy;
    std::vector<TransformChange> transforms;
    EditVerb transformVerb = EditVerb::Translate;
};

// This log also defines the next .tour save. Evicting its first entry
// after 300 dabs could delete the very createTerrain they all reference.
// Keep forward commands and release old height patches as they age out.
inline constexpr size_t kUndoLimit = 300;
inline void ExpireUndo(EditCmd* history, size_t count) {
    if (count > kUndoLimit) {
        auto& old = history[count - kUndoLimit - 1];
        old.undoExpired = true;
        old.groupStroke.before.clear();
        std::vector<TerrainChange>().swap(old.landscapePatch);
    }
}
inline size_t UndoableCount(const EditCmd* history, size_t cursor) {
    size_t n = 0;
    while (n < cursor && !history[cursor - 1 - n].undoExpired)
        ++n;
    return n;
}

class EditorApp; // command execution lives on the app (world access).

} // namespace editor
