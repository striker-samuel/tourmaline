# ProjectScenes — the runtime scene-instance layer

[`app::ProjectScenes`](../app/src/ProjectScenes.h) manages scene instances
and asset pins over a shared [`ProjectRuntime`](../app/src/ProjectRuntime.h).
Game code selects scenes with numeric IDs or generated `project::scenes`
keys.

## Resolving a scene ID

An appmanifest v2 `.tapp` specifies the entry pak and cooked scene name
plus the ordered `[paks]` list. Each listed pak must supply its own
`#ids` table. `ProjectRuntime::Load` discovers these tables in mount order
and builds the content registry. See the [SMPA format](pak_vnext.md).

`ProjectScenes::ResolveSceneTarget(id, err)` looks up the scene's owning
pak and `ContentRecord::sceneName`, finds the matching cooked scene with
`ListPakScenes`, and caches the name and index. A missing named scene
fails resolution. An empty name is unambiguous only when the pak has
exactly one scene. Recook a multi-scene pak with missing names.

## Scene instances

For a host with a live world, reuse its runtime and `smvk::OverlayVfs`.
Here `resources` and `streamer` are pointers to the host's resource manager
and texture streamer. The scene keys are illustrative.

```cpp
std::string err;
app::ProjectSceneRuntimeContext services{runtime, vfs, resources, streamer};
app::ProjectScenes scenes(services);

auto church = scenes.LoadScene(world, project::scenes::Church, err);
if (!church || !err.empty()) return; // Report err before continuing.
auto crypt = scenes.LoadSceneAdditive(world, project::scenes::Crypt, err);
if (!crypt) return;
if (!scenes.RemoveScene(church, world, err)) return;
```

The service retains the bound pointers. Hosts can also pass them explicitly
with `LoadScene(world, resources, streamer, sceneId, err)` and the matching
`LoadSceneAdditive` overload.

- **`SceneHandle`** — 64-bit generational (generation `<<32 | index`,
  generation starts at 1; all-zero = "no scene"). The same shape as
  the gameplay handles (`MeshEntityHandle` / `AnimatorHandle` /
  `AudioSourceHandle`): gameplay structs compose these by value and
  default them to zero. `RemoveScene` bumps the slot's generation —
  stale copies fail validation forever, a freed slot's replacement can
  never be resolved by accident.
- **`LoadScene`** loads the replacement before removing the instances
  previously loaded by this service. If loading fails, the old instances
  remain live. If removal fails after a successful load, the method returns
  the new handle and sets `err`. Check both.
- **`LoadSceneAdditive`** keeps existing instances. Both load methods
  register a fresh `tour::WorldPage` through `World::LoadPageFromPak`
  and run the shared post-load processing for animation, static flags and
  merging into the world hierarchy.
- **`RemoveScene`** = `World::UnloadCluster` (the merged scene rebuild
  drops the scene's nodes) + the ownership release (below).
- The constructor's **adopt-or-open pass**: every manifest pak is
  adopted from the host's existing VFS mounts when present (a
  `--project` launch already preloaded + mounted the set —
  `ProjectRuntime::AdoptPakBackend` feeds them into the façade's cache
  so its reads serve through the SAME image), else preloaded in
  parallel, then mounted in manifest order at priority 10. One pak
  image per archive in memory, whatever opens it first.
- The public `clusterLoader` callback has type `ProjectScenes::PageLoader`.
  The default loader requires a resource manager. GPU-free tests in
  [test_pak_host.cpp](../tests/test_pak_host.cpp) supply an offline page.

## Ownership-aware prefetch

```cpp
if (!scenes.Prefetch(project::sounds::bells, err)) return;
// Keep the pin while the sound is needed.
scenes.Release(project::sounds::bells);
```

- `Prefetch(id, err)` opens the owning pak and pins the ID on success.
  For scenes it also resolves and caches the `SceneTarget`. Each
  `Release(id)` drops one pin. Pins survive scene removal.
- **The ownership registry**: a loaded scene OWNS the assets registered
  against it (`SceneAcquireAsset` — scene-aware layers register at
  their discover points; the audio layer registers each scene's sound
  ids). `IsHeld(id)` is true while ANY scene owns it or a pin exists.
  `RemoveScene`'s `releasedAssets` out-param reports the ids whose LAST
  owner went away and that carry no pin — exactly what decoded-form
  caches (audio clips) evict. "Shared or explicitly prefetched clips
  remain cached."
- v1: pak backends stay open for the runtime's lifetime (the archive
  is the IO channel + mount surface). The ownership registry is the
  machinery a future image-eviction policy would drive; eviction itself
  waits for a measured need.

## Where it runs

Run scene operations on the main/render thread. In a `--project` launch,
the host starts preloading the paks before Vulkan initialization.
`LoadProjectWorld` loads the manifest's entry scene separately. Subsequent
`LoadScene` calls replace only instances tracked by that `ProjectScenes`
service. The host's independently loaded entry scene stays in the world.
