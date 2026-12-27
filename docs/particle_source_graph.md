# Particle source graph and brush-authored emitters

Particle Lab compiles typed point sources into emitter rows. It uses the same
`tour::Document` as the placement and gameplay graph foundation.
The graph contains stable node IDs, named typed plugs, validated links,
and node attributes. Source evaluation is CPU-side and produces either existing
`smvk::ParticleEmitterGpu` rows or `smvk::MeshParticleEmitterGpu` rows,
depending on the sink rendering mode. The GPU's particle state, spawn scheduling,
simulation and rendering are unchanged.

## Nodes and plugs

| Node type | Input | Output | Owned attributes |
|---|---|---|---|
| `particle.source.anchor` | — | `points: particle.points` | editor orbit target |
| `particle.source.painted` | — | `points: particle.points` | stroke selector |
| `particle.source.heightfield` | — | `points: particle.points` | terrain-group selector |
| `particle.source.placement` | — | `points: particle.points` | current placement result selector (reserved) |
| `particle.filter.height` | `points` | `points` | minimum/maximum world Y |
| `particle.emitter` | `sources: particle.points` (multi) | — | rate, lifetime, size, speed, radius, tint, billboard/mesh mode, mesh bin |

Source plugs are *positions and normals*, not GPU emitters. The emitter
sink maps representative positions to world-space GPU emitter rows. Each
sink's rate is a **total** budget distributed across its resolved points
rather than multiplied by every dab. A finite row budget is enforced;
extra source points are deterministically downsampled and the caller
receives a warning.

External source kinds can use any `particle.source.<provider>` type name.
`Graph::AddSource` creates the standard typed `points` output, and
`Evaluate(graph, provider, capacity)` resolves each source through the
caller's `SourceProvider` callback. Providers can sample mesh surfaces,
spline paths, terrain windows, particle event streams, existing placement
points, or simulation/gameplay data without teaching the particle core about
their storage types.

This is a *source graph*, **not** an unrestricted custom shader or GPU
simulation graph. Expanding it to a full VFX graph should layer additional
typed particle-operation nodes and a GPU IR over this boundary.

## Editor workflow

### Author a reusable project source

Open a project and select **Particles**. No scene, package or game code
is required. **New effect** starts a billboard at the origin. Edit its
rate, size and color, then choose **Preview graph**. Scene point sources
need world data. Use **Solo emitter** to audition a billboard in isolation.

**Save effect** (Ctrl+S) writes a `.tourfx` in the browsed content folder
and registers its GUID. **Save copy** (Ctrl+Shift+S) creates a separate
identity. Double-click an effect in Assets to reopen it. The asterisk
tracks unsaved edits, including node positions. A save checks the original
source and GUID before replacing the file. If another tool changed it,
use **Save copy** to keep both versions or **Discard** to load the
current file. A clean effect can also be reloaded explicitly.

The editor reads and writes UTF-8 `tourfx 2` with `node` rows (ID, X, Y
and serialized particle attributes) and `wire` rows (ID, source ID,
output, destination ID and input). Each emitter may own a motion graph
with a `program` header and local `op` and `edge` rows. The loader
limits the source to 1 MiB,
checks topology and requires an emitter. Draft history and preview state
stay local. The project cook compiles the source into an [effect plan](particle_motion.md#cooked-effects). The game loads that plan by asset ID.

Select an emitter in **Particles** and use **Behavior** to switch from
continuous emission to a wall or surface burst. **Solo** uses a local
anchor. Graph playback requires a source. Adjust the wall scatter, delay
and settling time or the surface offset, release and speed limit. A drag
is one undo step. Changing a parameter restarts the motion at tick zero
and keeps the kernel key. The 60 Hz preview uses the same [motion
programs](particle_motion.md) as the device tests. An idle, paused preview
reuses its last image. Closing it releases the motion pool.

### Edit a scene graph

1. Open a scene and choose **Window > Particle Lab**. The initial emitter
   takes saved painted points, so an empty scene starts quiet. For an
   immediate preview select **Add > Orbit target** in the lit viewport.
   **Add > Terrain points** samples the island around the camera target.
2. Select a source and choose **Add > Emitter** to share it between effects.
   Adding a source connects it to the selected emitter or the first emitter.
   To wire nodes manually, click an output and then an input. An emitter
   accepts several inputs. A filter accepts one and replaces its previous
   wire only when the replacement validates.
3. Click a wire to insert a height filter or disconnect it. Select a node
   to edit its properties. Drag nodes to move them, middle drag to pan,
   scroll to zoom, and use **Fit** to see the graph. Use **Delete** on a
   selected node or wire. The last emitter stays in the graph.
4. Use **Undo** and **Redo** or Ctrl+Z and Ctrl+Y with the lab focused.
   The lab keeps 64 edits separately from world history. A continuous
   slider or node drag is one edit. The preview updates during the drag
   and the scene recovery file updates on release.

The scene stores graph settings under `particle.source.node.<id>`,
`particle.source.link.<id>` and `particle.source.layout.<id>` in
`.tour` editorSettings. Invalid topology falls back to the default graph
with a visible warning. The canvas supports 128 nodes and 512 wires.
These settings are editor-only. A game can supply its own `SourceProvider`
and submit the evaluated rows to the renderer. The same authoring controls
are available over [editor TCP](editor_tcp.md#particle-lab).

### Isolated GPU preview

Select a billboard emitter and click **Solo emitter** to audition it at
the origin even with no source points. **Preview graph** takes the sprite
rows from the lit viewport or effect document, recentres them and keeps
their relative positions. The graph mode needs live points. The solo mode
also works while sculpting with MatCap or Unlit.

**Particle Preview** can dock beside the island or move to its own window
through **Window > Separate windows**. Right drag orbits, the wheel zooms,
and **Home** restores the camera. Pause, step (1/60 s), play and restart
control this preview only. Closing the preview parks it. Neither the camera
nor the transport creates a graph edit.

The isolated view runs the ordinary GPU emit, simulation and premultiplied
sprite shaders against a neutral 512×320 target. It has a separate pool of
8,192 particles. Restart retires the previous generation through the normal
GPU free list. The fractional emission carry can shift the next birth by
less than one spawn interval. Programmed mesh bursts use a separate
depth attachment and bounded pool. Use the world viewport for scene depth,
continuous mesh emitters, weather, lighting and final post-processing.

### Integration points

- **Surface brush:** parented stroke points are resolved live by
  `EditorApp::BuildPlacementPointCloud`, reused for particle inputs.
- **Terrain** uses the live registry heightfield for selector -1, with
  nine samples three metres apart around the orbit target. Explicit terrain
  groups use a 4×4 grid on the selected group's heightfield.
- **Placement:** the current accepted PlacementGraph preview candidates
  become source points. The preview must be valid and fresh.
- **WorldRenderer:** external emitter rows are copied into a stable
  slot range after demo rows and before transient bursts. Source updates
  are retained by the renderer across frames; the GPU emitter buffer
  remains per-flight with GPU-owned fractional spawn carry.
- **Dust rendering:** the alpha-blended ground dust mode comes from the
  preceding ground-dust PR on which this change is stacked.

## Mesh emitter compilation

The emitter sink supports a `renderMode` of `kBillboardRender` (default)
or `kMeshRender`, with a `meshId` in the eight-bin GPU mesh-particle table.
`Evaluate` returns billboard rows in `Result::emitters` and mesh rows in
`Result::meshEmitters`. Both count toward the supplied evaluation capacity.
Mesh rows retain rate distribution, life, size envelope, tint, source point,
and a stable per-row seed. Attribute serialization uses `v2` and reads
existing `v1` documents as billboard emitters.

The editor exposes **Renderer** (Billboard or Mesh)
and a **Mesh bin** selector on the emitter sink. Mesh emitter rows
are forwarded to `WorldRenderer::SetExternalMeshParticleEmitters`, alongside
the original billboard rows. The renderer creates its own `MeshParticles`
pool, runs GPU emission and simulation (including a lifetime tail after emitter removal),
culls and bins particles against the
main RenderView, builds indirect draws, and renders spinning instances with
`meshparticles_draw.vert.hlsl` and the placement diagnostic unlit fragment
shader. Main's GPU read hints synchronize compute outputs and indirect draws.

**Geometry contract:** mesh IDs map to the indexed prototype bins registered
via `AttachGpuPlacementRuntime` (up to eight). Invalid or unseeded bins are
skipped; no arbitrary asset lookup is performed by the emitter. Meshes use
placement's static vertex/index heap. A project without registered placement
prototype geometry can still author mesh particle settings, but it will not
produce mesh geometry until the host registers valid prototypes. Per-bin bounds use placement prototype bounds when registered and a
conservative fallback sphere otherwise. Lit material selection remains a
follow-up improvement; the current mesh draw uses the placement diagnostic
unlit shading path.

The graph stores **editor settings**, not a cooked runtime graph asset. Runtime
applications can call the external mesh emitter API with compiled rows.

## Current limitations / follow-up work

- The GPU supports 32 sprite emitters shared with world, demo and
  transient sources. The editor reserves 11 external rows. There is no per-emitter stable-ID
  rebinding across topology edits, and no indirect GPU emitter allocation.
- Surface strokes and the particle graph are editor-only until a future
  cooked graph asset + world-component schema is introduced. Runtime
  applications can already inject their own evaluated emitter rows.
- Terrain sampling is local or representative. Dense field
  sources should use tiled GPU emission/placement buffers rather than
  allocating thousands of CPU rows.
- No general terrain-clamping simulation, soft depth-fade or sorted
  transparency is added here; see the ground-dust PR.
- The live renderer preview is GPU-dependent; `particles_tests` verifies
  typed graph validation, filtering, serialization and emitter compilation
  without graphics.

The intent is to keep sources **open** and domain-independent while
allowing future GPU placement kernels, terrain tiles, ecotope weights,
mesh sampling and runtime scene graph nodes to supply the *same*
`particle.points` plug type.
