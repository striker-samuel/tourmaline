# Editor brush interactions

A brush describes a footprint and a gesture. A target decides what the
gesture means, who may edit it, and how changes reach the world. The same
tip can carve a heightfield, paint a placement mask or mix palette entries.

## Where to paint

Choose **Brush** in Layout. The right Inspector holds the preset, tip,
radius, strength and spacing for Sculpt and Scatter. Choose **Channels**
to paint ecotope weights, placement density or coverage. The toolbar
switches to brush tools. Choose **Off (B)** to return to object editing.
Tap **B** to toggle, or press **Space** for quick settings by the cursor.
Hold **Alt** to reverse Raise, Lower or Rake, or swap Scatter and Erase.
Release it to resume the selected operation. **Shift** smooths while sculpting.
Right drag orbits in brush mode. In Select, a terrain click sets the orbit
pivot. **F** frames that patch and **Shift+F** fits the full scene.
In Channels, **Alt + left click** picks the mix, density and coverage
under the pointer in the map or viewport. This keeps your current brush
operation and creates no stroke.

Open **World Map** with **C**. Use **Scene** for heights and scatter, or
**Channels** to edit terrain masks. Channels open at full opacity.
Adjust the footprint directly in the Inspector and drag the curve to change focal shift. Choose **Paint** to show the same
Inspector as the 3D view. **Pan**, **Pin** and **Ruler** use the canvas
without stamping. **Clear** removes the pin and ruler. Map coordinates
and tool hints appear along the bottom. **Left** and **Right** collapse
each side of the workspace and restore the open tabs.

Save, Undo and Redo follow the active document. In the Channels map,
Save writes the displayed terrain source, including when you opened
it separately. Check the source name in the Inspector before saving.
To change grid spacing and the number of cells, open **Options** and
select **Workspace**.

## Stroke and depth controls

Choose **Stroke** under the sculpt or scatter preset in the Inspector.
The viewport and World Map use the same choice for each tool. Preset files still store spacing and the tip independently.

- **Freehand** paints continuously with the current spacing.
- **Dot** stamps the press point. **Drag dot** stamps the release point.
- **Line** connects the endpoints using the target's spacing and dab limit.
- **Drag size** sets the radius from horizontal world distance (0.5–256 m).
  A click keeps the pressure-adjusted radius.
- **Drag force** scales strength from 1% to 100% over one brush radius.

Only Freehand edits during the drag. Other modes apply on release. The
ring previews the stamp radius and location. A line connects the anchor
to the pointer during a drag. Use Spacing in the Inspector for Freehand
and Line. Automated sessions select the same tools with `brush S gesture`
and can replay them in either view (see [editor TCP](editor_tcp.md)).

Leaving the editable surface clears the pending points. Re-entering starts a new
segment. Cancel to discard the gesture.

For sculpt or World Channels, open **Profile** and enable **Depth mask**.
The horizontal line represents the sampled terrain height. Drag the orange
diagram vertically to move the band, or double-click to center it. Positive
**Imbed** moves down. **Half depth** sets the distance to either boundary.
The scale adapts to show both limits in metres. The strip on the right
shows how strongly heights contribute, from black (protected) to white
(full weight). The separate profile graph controls radial falloff.

## Inspect the terrain

Press **F5** over the primary viewport to see the selected terrain geometry
while sculpting. Open **Terrain shading** or the toolbar preview menu for
the color key and grid spacing in metres. Green marks displaced subcells,
yellow marks the finest regular patches, then orange, red and magenta mark
progressively coarser patches. A full fallback block is also magenta.
The key describes the nominal spacing between rendered vertices. The
sculpt panel reports the spacing of editable height samples separately.

F5 takes priority over channel overlays. **F2** restores Unlit editing and
**Shift+F2** restores MatCap. A baked viewport keeps priority for the single
live renderer, so close it or change its mode to inspect the primary terrain.

Hold **B** and drag horizontally with the left button to change the radius.
Dragging right by 140 pixels doubles it. Dragging back restores it. This
works over the live terrain and the 2D map without placing a dab.

## Editor responsiveness

Open **Viewport performance** or the toolbar preview menu. Under **Editor
window**, try **Mailbox** and a **90** FPS limit if brush feedback stalls
on a 60 Hz display. Mailbox lets a newer frame replace one waiting to be
displayed. A limit keeps a light Unlit view from rendering continuously at
maximum speed. The default is Immediate with no frame limit. An **Active** line appears when
the actual presentation mode differs from the request.

Start the same session with `Editor --present mailbox --max-fps 90`.
Use `--max-fps 0` to remove the CPU cap. A presentation change rebuilds
the swapchain once at a frame boundary. The scene and undo stacks stay
open. For diagnostics, set `TOURMALINE_EDITOR_BRUSH_TRACE=1`. In each
`[BrushFrame]` line, `acquire` includes `fence` for the previous use of
the frame slot, `readback` for completed data and `image` for acquiring
a swapchain image. The `tcp` field times the editor-thread command. It
excludes socket traffic and the following frame's mask publication.
Timings are in milliseconds.

Add `--profile` to `tests/editor_tcp_replay.py` to enable tracing and print
the median, p95, maximum and slowest frame for each group. `all` includes
startup and every captured frame. `pointer` reports whole CPU frames by
tool and action. `tcp` groups editor-thread handler times by accepted
command name (`cmd`). Arguments, authentication messages and rejected
requests are omitted from this label.

`live` measures rendering the live layer. Synchronous replay screenshots
and diagnostic readbacks are recorded under `capture`, including `png`
for encoding and writing. `pixels` measures the crop readback and analysis
inside a TCP pixels query. `recreate` measures the swapchain rebuild on a
resize or a presentation change. These fields overlap with their parent
times, so avoid summing them. For interactive comparisons, repeat the same
route without `--check-pixels` and keep the shared pipeline cache enabled.

## Reading the brush cursor

The outer circle shows the radius. Inside it, the World Map and the
viewport trace the half-opacity boundary of a square, chisel or imported
alpha. Follow stroke turns this guide with the current segment. A break in
the stroke starts the next dab at the configured angle. A rake without
an alpha shows the edges of its teeth. With an alpha, the guide shows
the mask boundary and the tip popup shows the combined pattern.

The guide samples a 24 by 24 grid to keep dense masks cheap. Small
features can disappear at this scale. The World Map skips the inner guide
below a six-pixel radius. Falloff, texture, inversion, depth and terrain
filters determine how much force reaches each point. For sculpting, use
**Show affected samples** to see actual height changes after rounding.

## Fast World Map strokes

Sculpt, Scatter and World Channels follow intermediate mouse and pen
positions even when several arrive in the same frame. Dragging off the
map breaks the line. Returning with the button held starts a new segment
within the same undo entry. Release outside to keep the last valid contact.

Each tool keeps its own pressure switches for radius and strength.
Switching from Clay Buildup to Dense Foliage and back preserves the
full sculpt radius. Opening the preset menu refreshes the available
presets. The list stays stable until you close it, even if a preset
file changes on disk. The [TCP preset commands](editor_tcp.md#presets-and-pen-controls)
load the same display names and report the active tip.

The World Channels
eraser restores the active layers like Ctrl-paint. Pressure and eraser
state travel with each queued contact, so lifting the pen before the
next frame preserves the taper. See [TCP pressure paths](editor_tcp.md#pressure-paths)
to replay the same gesture with explicit pressure values.

The map samples up to 64 intermediate positions from the active pointer
per frame and checks every reported position for exits. Longer trails
spread those samples over the frame. Keyboard and viewport events do
not consume the budget. The final cursor is processed separately.
The input bridge retains pressure for the most recent 256 ImGui event IDs.
Older contacts fall back to the current pressure.

## Sculpting in perspective

When editing a scene heightfield in the viewport, each drag follows the
terrain as it was when you pressed. Raising or carving underneath a held
cursor cannot trigger another dab by itself. The guide follows the live
relief at the anchored footprint. Release and press again to pick against
the new surface. TCP viewport strokes use the same rule. World Map strokes
already use map coordinates and need no projection.

## Sculpt on a coarse grid

**Fit tip to grid** is on by default for scene heightfields in the World
Map and the viewport. It widens a small tip until a sample at the worst
position, a grid corner, reaches the half-strength core. A narrow crease
needs more room than a round tip. Rakes also need a sample across each
tooth. Expansion stops at eight sample spacings or 256 m, whichever is
smaller. Switch fitting off to keep just the 0.8 spacing minimum.

The panel shows the effective radius at full pressure. The cursor, dab
spacing and writes use the same footprint under pressure. The requested
radius remains in the preset. On a 40 km, 4096-sample terrain, a 3 m
smooth round tip reaches 13.81 m with fitting on and 7.81 m with it off.

The stored height step is the terrain height range divided by 65,535.
A 5,120 m range gives a 7.81 cm step. Even a direct hit with less than
3.91 cm of additive force can round away. Fitting preserves the requested
force, alpha, depth mask and texture. **Show affected samples** previews
the changes after rounding when zoomed in. Gold dots rise and cyan dots
fall. Smooth and Flatten can leave already level ground unchanged.

**Live height changes** shows the net change since you pressed the mouse
or pen. Green marks raised ground and yellow marks lowered ground. In a
side view, a small ring marks the starting height and a line connects it
to the new height. Release or cancel the stroke to clear the overlay. The
World Map and viewport share the setting. The overlay samples up to 4096
cells per view on large strokes. Every changed cell still goes into undo.

## World channel radius

The World Map and the viewport share a brush and one size range. The
minimum is one source mask sample spacing. The maximum is 256 spacings,
bounded by the map width and the 40 km preset limit. Selecting a preset
fits its radius to the active map. Source spacing is independent of the
resolution used to publish the painted channels to the GPU.

## Check scatter density

Hover over the landscape with Scatter active. The World Map and the
viewport overlay show the painted mask under the cursor and the number
of accepted placements out of all candidates in that 128 m tile. The
mask is one input to the graph. Filtering and minimum spacing can still
remove candidates. A painted tile outside the 16-tile preview window
is labelled separately from an unpainted tile.

## Use the existing interfaces

1. **Resolve a contact.** The viewport supplies a world hit and pressure.
   The map supplies the corresponding XZ and ground height. A miss or an
   occluding ridge breaks interpolation. The next valid point starts another
   segment in the same gesture.
2. **Choose the document on press.** `EditorApp::BrushTargets` binds a
   compiled `StrokeInteraction<EditorApp, BrushContact>` by key. Its
   callbacks apply a contact, break a segment and finish with Commit or
   Cancel. Both scene views use these interactions. The Ecotopes tab edits
   the same channel document directly.
3. **Choose the operation by meaning.** `editor::brush::MaskProgram`
   validates the preset and binds operations at segment start. It stores a
   copy of the properties, compiled palette weights and typed callbacks.
   No string lookup runs per texel. Editing a property never exposes its
   memory offset to an asset.
4. **Publish through the owner.** The terrain patch, scatter graph and
   source mask tiles each own different undo records. A shared control
   changes the next stroke. There is no separate map copy of the world.

| Target | Value and legal operation | Storage and live update |
| --- | --- | --- |
| `terrain.height` | Metres. Raise, lower, flatten, smooth or rake. Signed tips can raise banks while cutting a crease. | An attached terrain stores sparse R16 overrides. Dirty samples update the atlas, page bounds and intersecting placement windows. Procedural groups use terrain commands. |
| `placement.scatter` | Graph-local density. Deposit or erase coverage. | The graph owns its stroke history. The CPU preview evaluates active cells and draws an overlay. |
| `surface.ecotope` | Weighted palette IDs. Blend, remove selected contributors or fill remaining weight. | Up to four explicit indices per texel. Unspent weight comes from the source. Palette changes can also affect placement membership. |
| `placement.density` | Normalized scalar. Set, add, subtract, multiply, min or max. | Green source lane. Published at the channel's configured resolution. |
| `terrain.coverage` | Normalized scalar with the same operations. A value below 0.5 cuts a hole. | Alpha source lane. Coverage changes invalidate terrain hole metrics. |

### Add a scalar operation

Register compiled behavior once during setup, before inspecting any presets.
A registration fails for a duplicate key, invalid key, empty label or null
callback. Keep the table alive for every bound segment. Finish registration
before any worker reads it.

```cpp
#include "editor_brush_presets.h"

bool RegisterProjectBrushes() {
    return editor::brush::ScalarMasks().Register(
        "project.inverse", "Invert",
        [](float current, float) noexcept { return 1.f - current; });
}
```

The operation appears in the scalar operation menus. Select it for density
and save the preset. The resulting property is
`placement.density.op=project.inverse`. The callback computes the desired
destination. The brush clamps it to [0,1] and applies flow, falloff, pressure
and channel weight once. A zero weight locks that lane even for Smooth or
Restore. Invalid numeric results leave the lane alone. Loading the preset
on a host without that key fails before applying any properties.

### Add a palette operation

Use `editor::brush::PaletteMasks()` instead. The callback receives the
current `EcotopeMix` and a mutable `EcotopeTable::Weights` destination.
Each slot addresses a row. Its weight is in [0,255] and the sum cannot
exceed 255. The caller applies the brush strength and reduces to four
contributors. An invalid result falls back to the current weights.
A scalar operator cannot be selected as a palette operation.

`surface.ecotope.op` selects `blend`, `remove` or `underpaint`. A manually
authored pair uses `ecotopeIndices=3 5 0.25`. An eyedropper sample can use
`ecotopeMix=4 90 3 60 0 42 2 18` for four index-weight pairs, leaving
45/255 for the local source. These two forms are mutually exclusive.
Underpaint fills only the source remainder. It skips an ecotope sample
if the combined blend needs more than four rows. Existing contributors
keep their weights and other enabled channels can still paint.
Presets contain data and stable keys. They never contain executable code.

## Extending the target set

Consider the following as design guidance. The table above lists implemented
targets. An extension needs a writable source document, coordinates, a
unit, a legal operation set, a dirty region, undo and persistence. A runtime
channel's `ValueKind` identifies storage. Its meaning determines which
interactions are valid. Check the owning world, domain, semantic identifier,
actual provider type, edit permission and residency before offering a tool.

| Candidate | Suitable interaction | Boundary |
| --- | --- | --- |
| Wind | Vector stroke along the path, intensity and direction controls | Blend components in physical space. Opposite winds can cancel. |
| Weather | Discrete profile assignment with scalar influence | Profile IDs are categorical. Never interpolate IDs or temperatures as wind. |
| Material layers and wetness | Normalized weights, redistribution under locked layers | Write the authored mask and keep the packed GPU representation derived. |
| Roads and rivers | Spline width, grade and bank handles, or distance-field masks | The spline owns edits. Rebuild affected raster tiles. |
| Object properties | A typed getter and setter on eligible selection handles, with a value range and units | Validate handles and capture the old value once per object. |
| Navigation | Authored cost and exclusion masks | Rebuild walkability. Keep generated navigation geometry read-only. |
| Fog and particle emitters | Volume contact or projected density field, with a depth range | Explicitly choose a 3D slice or volume before changing depth samples. |
| Probes and streaming | Inclusion masks or density goals | Invalidate derived caches. Never paint resident descriptors, acceleration structures or streaming state. |

`WorldChannels` describes runtime providers. The terrain editor uses the
source document because it owns the editable pixels and the save contract.
A new provider does not become editable just by registering it. A new
interaction type can use its own `tour::brush::Interactions<T>` and compiled
callbacks without adding alternatives to every other brush.

## Wide world-channel strokes

The 2D map, viewport and TCP use the same distance spacing. A single
mouse event can cross several intervals. Wide, unfiltered paint strokes
process up to 16 contacts together when the radius spans at least 24 mask
pixels and all active operations allow parallel calls. This includes mixed
presets such as Fill unpainted weight, Add density and Multiply coverage.

Each worker owns a set of tile rows. It applies the contacts in order,
rounds each result to bytes and checks the updated coverage before the
next contact. A newly cut hole locks density and palette edits until
coverage recovers. Built-in palette operations only need rows present
in the brush or source pixel. Project callbacks can introduce other rows,
so the editor checks their full result. The editor commits changed rows
after all workers finish and keeps one undo entry per gesture.

The World Map groups consecutive positions delivered in one frame when
the pressure and eraser state agree. Rotating a local alpha or stencil
starts a fresh batch. Keep the original contacts for an exact comparison.
Reconstructing intermediate positions from the endpoints of a straight
line can change the last bit of a painted mask after projection and rounding.

The editor partitions work by the number of affected texels or dirty tiles.
Up to 24 participants share this work, including the editor thread.
The cap is lower on smaller machines. A 24-thread CPU can use up to 18.
Smoothing reads a consistent neighborhood across tile boundaries
and finishes each dab before starting the next. Height, slope and depth
filters also evaluate one dab at a time. Sampling a paged heightfield stays
on the editor thread.

The optional fourth argument to `Register` is a `tour::brush::Evaluation`.
Project callbacks default to `EditOnly` and run on the editor thread.
Use `Preview` for deterministic, side-effect-free callbacks that permit
repeated evaluation. Use `Parallel` when they also permit concurrent
calls across different cells. A locked channel never restricts the other
operations. See [dab forecasts](editor_tcp.md#preview-a-world-channels-dab)
for the same read-only checks over TCP.

The editor packs dirty preview tiles independently, then publishes tile
IDs and placement changes in order before rendering. Undo and cancel use
the same publication path. The brush trace separates dab evaluation and
mask publication from rendering.

## World resolution

Open **World Map → Resize** or **Resize World** in the Channels Inspector.
The preview shows the new dimensions, sample spacing and raw channel size.
Change the square extent in metres independently of the two source grids.
Height widths run from 1024 to 8192 in steps of 1024. Channel widths run
from 256 to 40960 in steps of 256. **Half maps** and **Double maps** adjust
both grids within these limits and keep the footprint. A 40 km world with
4096 height samples has a pitch of 9.765625 m. Entering **5** for metres
per height sample selects 8192 samples, about 4.88 m apart.

The channel table previews the proposed grid and its cooked density.
**S** denotes a resolution slot, **E** a named ecotope row, and a
hexadecimal number a live registry ID. The packing column shows source
lanes followed by cooked lanes. A dash means there is no independent
grid. Shared-border grids count intervals between samples. Changing the
terrain extent changes the spacing of world-bound cloud and wind samples
without resampling their own textures.

**Nearest neighbour** keeps hard edges. **Bilinear** interpolates adjacent
samples. **Adaptive** averages the area of each new cell when shrinking
and uses bilinear interpolation when enlarging. Ecotope indices and their
painted weights always travel together by nearest neighbour.

Save shared source changes first. **Create resized copy** registers a
sibling terrain asset and a new scene. The terrain stretches around its
centre. Heights retain their vertical scale and include the scene's sculpt
edits. Objects and splines keep their world coordinates. Check their fit
after changing the footprint. The original scene stays open.

**World preset** controls cooking for the existing terrain. Full, Half
and Quarter apply a single resolution to every channel. Balanced keeps
height, coverage and navigation full and halves ecotope and density.
Choosing a preset replaces individual overrides. Adjust **Channel
overrides** afterwards, then **Save** and recook. Existing scenes
with sculpt edits on a reduced grid reopen on that exact grid to
preserve sample indices. A resized copy of such a scene starts from
the edited surface at its recorded resolution.

## World Channels history

Hover **History** in the channel Inspector to see the available undo
and redo steps, their combined memory use and the separate Restore data.
The same figures are available through the authenticated editor command
`brush S history`.

A gesture saves each modified 32 × 32 block once, independently for the
RGBA mask and the ecotope palette weights. The live 256 × 256 tiles stay
contiguous for preview and saving. Undo and redo exchange the captured
blocks directly, including the original palette slot order. Undo is
limited to 128 gestures and 128 MiB of snapshots. The most recent gesture
always remains intact, even when it alone exceeds the budget.

Restore refers to the source as loaded. Saving or evicting an old gesture
leaves those source values available. Cancel and undo release any Restore
blocks first touched by the discarded edit. Redo captures those values
again before applying the edited blocks. Reloading clears both histories
and establishes a new Restore source.

## Reproduce an isolated diagnostic

Build the Editor with Ninja. Use a disposable project copy, a private
`TOURMALINE_EDITOR_PREFS_DIR` and the shared Vulkan pipeline cache. Set
`TOURMALINE_EDITOR_BRUSH_REPLAY` to a positive cycle count and
`TOURMALINE_EDITOR_BRUSH_TRACE=2` for pass samples. Opening a scene with
a reachable landscape and a scatter graph runs the hidden replay. It checks
edit counts across undo, redo and undo for each tool.

For pixel comparisons, set `TOURMALINE_EDITOR_BRUSH_CAPTURE` to an existing
empty directory in a separate run. Captures read the primary viewport
before ImGui composition. Compare before with undo and after with redo.
Scatter marks are editor overlays and must be tested separately. Exclude
capture runs from timing results. The trace's CPU work estimate subtracts
acquire and present from frame time. Report the viewport extent separately
from the window size.
