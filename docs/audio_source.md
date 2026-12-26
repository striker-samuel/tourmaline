# The AudioSource node — authored emitters, sound assets, runtime playback

The AudioSource pipeline has three stages (authoring → content →
playback). The design rule throughout: **a sound slot is an ASSET
REFERENCE, never a playing voice** — clips are shared by many emitters;
playback belongs to runtime state.

## 1. Authoring (the node association)

An AudioSource is an ordinary transform node + an `AudioSourceRow`
(`scene.tables.audioSources` — the inline-payload pattern, no pool):
`SceneAudioSource { volume, spatial, playOnLoad, minDistance,
maxDistance, sounds[] }` with `AudioSoundRef { name, assetPath,
soundId, gain, loop }` (`scene_payloads.h`). The emitter POSE is the
node's GLOBAL transform — parent the tower under the church and moving
the church moves the bell. Nodes are transforms; association tables
describe what they do.

`.tour` surface (the camera/exportSettings pattern — payload via
tabulated lines under the create):

```
createNode -at audioSource -p 0 -name "BellTower" -t 0 3 0;
	setAudioAttr -ref 0 -at volume -v 0.8;
	setAudioAttr -ref 0 -at spatial -type "bool" -v on;
	setAudioAttr -ref 0 -at playOnLoad -type "bool" -v on;
	setAudioAttr -ref 0 -at minDistance -v 2;
	setAudioAttr -ref 0 -at maxDistance -v 30;
	addAudioSound -ref 0 -name "Bells" -source "content/audio/bells.wav" -v 1 -loop on;
```

`-ref k` addresses the k-th create (`kCreateAudioSourceRefBase
0x02000000`); the SLOT NAME is the stable slot identifier (reordering
the list never breaks undo/history). Verbs: `setAudioAttr`
(volume/spatial/playOnLoad/minDistance/maxDistance/name/position),
`addAudioSound` (UPSERT by slot name), `removeAudioSound`.

Editor: Create → Audio source, the emitter inspector (volume/distances
drags, spatial/play-on-load, the sounds list), full undo/redo, tour
round-trip. Tests: `TourTests` (`TestAudioSource`), `SceneTableTests`.

## 2. Content (sounds as first-class assets)

- **Ids**: `.wav` sources claim `PlanAssetKind::Sound` in recipes
  (`include content/audio/*.wav`); identity is the `.wav.meta` sidecar
  GUID; ids allocate in the **0x4000 range** (scenes 0x1xxx, textures
  0x2xxx, meshes 0x3xxx, sounds 0x4xxx). The generated `project.h`
  carries `namespace sounds { inline constexpr SoundKey bells{...}; }`
  (typed keys — see below).
- **Pak blobs** store raw WAV bytes at the original logical path. Both
  `PakAssetKind::Sound` and `kCatalogKindSound` are **100** in SMPA.
  The persistent sound ID remains in the `0x4xxx` range.
- **The cooked scene** stores **numeric ids, never paths**: the scene
  blob's v18 audio section (`cluster_serializer.cpp`) writes
  `(node, volume, flags, minDist, maxDist, sounds[(u64 soundId, f32
  gain, u32 loop)])`. The pak cooker resolves paths → ids through the
  `--sound-id` map (the executor's pre-stage catalog ensure builds it —
  idempotent, first-build-safe). **A non-empty map with an unresolved
  referenced path FAILS the cook** (never silently omit); an empty map
  (bare cooks) stamps 0 = unresolved with a loud runtime warning.
- **Lookup** uses the sound row in the owning pak's `#ids` table.
  Appmanifest v2 lists paks in mount order and selects the entry scene.
  `runtime.ReadAsset(project::sounds::bells, err)` reads the WAV bytes
  through the session's content registry.

## 3. Playback (the scene-aware layer)

Use the [audio runtime](../app/src/AudioRuntime.h) with a live emitter.
If loading the scene here, use the [scene service](project_scenes.md)
and resolve `bellTowerNode` in the merged world **after** the load.
This example uses the generated sound key from sample 04.

```cpp
std::string err;
if (!app::PrefetchSound(project::sounds::bells, err)) return;
app::SetAudioSourceVolume(world, bellTowerNode, 0.5f);
auto voice = app::PlaySound(world, bellTowerNode, project::sounds::bells, 1.0f, &err);
app::ReleaseSound(project::sounds::bells); // Drop the explicit prefetch pin.
if (!voice.valid()) return;
// Keep the handle and call app::StopSound(voice) when playback should end.
```

The listener follows the camera by default. Call
`app::SetListener(pos, fwd, up)` to supply a custom pose.

- **Mixer**: per-voice pan (constant-power, `SetVoiceSpatial(vol,
  pan)`) — all spatial reasoning lives ABOVE the mixer.
- **Emitter states** use the owning page and page-local node as their
  stable key. The runtime looks up the current merged node through
  `World::pageMergedNodes` after a world rebuild.
  Per frame: linear min→max distance rolloff + right-axis pan against
  the listener, change-detected mixer commands.
- **Lifecycle**: `playOnLoad` autoplays the first slot once per scene
  life; a RemoveScene's rebuild drops that scene's emitters → their
  voices stop, everyone else keeps playing. The clip cache keeps a
  sound while ANY live emitter references it OR a `PrefetchSound` pin
  exists ("shared or explicitly prefetched clips remain cached").
- **Spawned emitters** (gameplay): `World::SpawnAudioSource(frame,
  parent, def)` → `AudioSourceHandle` (the typed gameplay handle,
  `entity_handle.h`); `World::DestroyAudioSource(handle)` bumps the
  generation — stale copies fail validation forever, the voices stop.
  Your gameplay objects compose the handles:

```
struct Enemy {
    smvk::MeshEntityHandle mesh{};
    smvk::AnimatorHandle animator{};
    smvk::AudioSourceHandle audio{};   // all default-zero
};
int Kill(tour::World* world, Enemy* enemy) {
    world->DestroyAudioSource(enemy->audio);
    world->DestroyMesh(enemy->mesh);       // (the mesh-entity surface)
    *enemy = {};
    return 1;
}
```

**Typed keys vs handles** (`project.h` + `entity_handle.h`): a KEY
names WHICH ASSET (`SoundKey`/`MeshKey`/... — immutable, shared); a
HANDLE names WHICH RUNTIME INSTANCE (World-owned, generational). The
dogfood: `samples/04_project_game` — the `BellTower` audio source in
`game.tour` rings the shared pak's `bells.wav` (looping, spatialized)
on scene load; run `GameProject.exe` after `GameProject_paks`.

v1 scope: linear rolloff + clamped right-axis pan, omnidirectional
emitters, one autoplay slot, WAV only (SDL decodes; everything
converts at load). Cones/occlusion/streaming/compressed formats are
forward work that does not change the authored node model.
