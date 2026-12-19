# Project assets in the editor

## Build and export

Each project-root `.tourrecipe` is an export profile. Open **Export settings**
in the Outliner and select a profile, or use **File → Build / Export**
(**Ctrl+Shift+C**) and choose **Active export settings**. The Outliner marks
the active profile. Editor preferences remember its GUID for this project,
including after renaming the recipe and its sidecar together.

Use **Duplicate**, edit the name and settings, then **Save recipe** to
activate the copy. A new name creates a separate profile. Save or discard
pending edits before switching. **Build Project** saves the selected recipe
and passes it to the project build pipeline. With no recipes present, the
window prepares a draft based on the open scene.

The recipe defines the entry scene, package ownership, dependencies and
bake stages. Individual scene cook defaults such as mesh LODs and capture
density remain in the scene. The Cook panel can create those overrides on
demand. Changing profiles leaves scene data alone.

## Sun

Choose **Sun** in the Outliner for the active environment's azimuth,
elevation, illuminance in lux, color and time of day. **World** controls the
environment source, sky, fog and exposure. The preview clock resolves
lighting from the authored base. An imported directional light can seed
an unauthored environment. **Copy imported directional light** explicitly
reapplies that source.

The live renderer reads the editable world's typed tables. The secondary
orthographic panels start unlit. Press **V** to switch between one and four
panels. The cooker materializes the authored solar emitter as a Sun in the
light table for runtime and bake consumers. It does not feed that
representation back into the editor.

## Procedural graphs

The [procedural graph guide](procedural_graphs.md) covers **Add**, project
GUIDs, map bindings and live preview. Keep source assets and their `.meta`
files together when moving or sharing them. The editor rebuilds its local
registry from these sidecars.
