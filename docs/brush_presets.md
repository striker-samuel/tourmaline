# Sculpt, scatter and world-channel brushes

Select **Brush** and choose an operation in Tool Settings. Click a preset
thumbnail or name. **Clay Buildup** deposits a broad plateau with a square
alpha. **Dam Standard** cuts a narrow crease with raised banks. **Soft
Round** builds up a feathered mound. All three are editable
`.brushpreset` files in `editor/brush_presets`. Open **Pen and presets**
to change the name and save a variation. The combo also lists the shipped
copies staged beside the executable in `brush_defaults`. A local asset with
the same name and kind wins.

## Reading relief

Press **Shift+F2** for terrain MatCap in the primary viewport. The toolbar
view menu and **Sculpt > Terrain shading** offer Clay, Silver and Terracotta.
Rotate **Light angle** to check slopes across a ridge. Increase **Relief**
to amplify shallow changes. This only changes how the height samples are
shaded. The mesh, picking, brush strength and saved heights stay the same.
Silver makes changes in slope particularly apparent. The channel overlay
takes priority while painting world channels. A viewport in F8 baked mode
also takes priority for the single live renderer.

**F2** shows terrain colors without lighting. Both editing modes allow
50%, 75% or 100% viewport scale and optional procedural detail. **F1**
returns to Lit. These controls are session settings. Use `--unlit` or
`--matcap` at startup, optionally `--matcap=silver` or
`--matcap=terracotta`.

## World channels

The [ecotope table](ecotope_palette.md) gives a terrain stable palette
indices. A world-channel preset can store the primary and secondary row
indices and the blend fraction with `ecotopeIndices=3 5 0.25`. Choose
**Mix foundation rows** to paint the three foundation weights directly.
Density and coverage have their own targets and strengths.

## Terrain sculpting

Choose **Raise**, **Lower**, **Flatten**, **Smooth** or **Rake**. An
attached terrain asset is editable directly in 3D or from **World Map >
Scene > Paint**. Selecting a procedural terrain group targets that group.
**Spacing** is a fraction of brush radius. Pressure can control radius
and strength independently. The terrain readout shows metres per sample
and the smallest height increment. **Show affected samples** marks the
individual changes predicted for a single dab on attached terrain. Gold
dots rise and cyan dots sink. The markers disappear when the samples would
overlap on screen or the radius exceeds 16 grid intervals. A smaller brush
cannot invent samples between grid points.

Use **Profile** to choose Smooth, Bell, Plateau, Crease or Linear. The
force graph shows the radial response. Orange indicates reversed force on
the banks of a crease. Only additive sculpt operations can reverse force.
**Focal shift** adjusts the width of the response. **Depth mask** restricts
the brush to a band around the ground at the center of each dab. **Half
depth** sets its half-width in metres. Positive **Imbed** lowers the band.
**Texture** repeats a second grayscale mask across world XZ. Adjust **Tile
size** in metres and **Influence** separately from the tip's local alpha.

## Rake and alpha masks

Pick **Rake** in the terrain inspector or world map, or load the Rake
preset. Drag to carve parallel grooves. **Teeth** sets the number of tracks
across the brush and **Tooth width** sets the fraction of each track that
cuts the surface. The pen eraser raises ridges. Use a larger radius or a
denser terrain grid if the grooves are finer than the terrain samples.

Open **Alpha** and choose a built-in shape or import an image. The editor
combines luminance and opacity, then resamples the mask to 64 × 64. White
applies full force and black protects the surface. The preview combines
the local alpha, falloff and repeating texture. The world texture stays
anchored as the brush moves. Rotation runs from world +X towards +Z.
**Follow stroke** adds the drag direction to that rotation.

The `tip` field embeds the mask and texture. The v2 suffix holds the
profile, focal shift, shape, depth, imbed and texture settings. A dash
means no image. A stream of `terrainPaint -pattern` commands or scatter
stamps can reuse the previous image in each slot with `=`. Replay needs
no source image. On attached terrain a stroke records one sparse height
patch in the scene. On procedural terrain, a drag is one undo step.
Esc restores the samples touched by the whole drag and preserves any
redo history. Flatten keeps the initial target height across tiles.
The scene stores ordered `terrainPaint` stamps. A `-continue` flag on
subsequent stamps restores the group on reopen. Each stamp still uses
the same terrain `-ref` and cooks independently. Existing ungrouped
stamps stay independent. World channels save into their own source tiles.

## Point-scatter density painting

Open **Placement Graph**. Select a scatter preset (which updates the
graph's Density, Transform and Spacing parameters) and enable
**Paint GPU instancer density**. The first activation inserts an
`EcotopeMask` multiplied with the graph density, before the Accept
node (or the Layer input when Accept is absent). This is a real IR field,
not a post-filter of the editor's dots; the engine has both CPU and GPU
evaluators for this operation. Painting only creates an authoring mask
for this active graph.

The viewport picks a mesh with the editor scene ray, a heightfield
with a terrain hit and a grid with its authored plane. Erasing removes
coverage. Each continuous stroke is one placement undo step. Missing a
surface breaks interpolation without ending the gesture.

Scene terrain paints into sparse 128 m cells, each with a 256 × 256
mask. The editor previews at most 16 nearby painted cells. Moving to a
different area changes the preview set. The document retains every stamp.
The editor draws accepted placements as colored points over the viewport.
Other domains use a mask over the placement domain.

**Important:** The editor preview uses the shared mask evaluation path,
but there is no separate GPU upload / runtime streaming asset pipeline
for brush masks. An integration using GPU runtime placement still needs
to bind the generated `EcotopeMaskData` and verify the GPU result against
CPU.

## Asset format

```ini
version=1
kind=terrain
name=Soft Sculpt
radius=12
strength=0.35
spacing=0.2
operation=0
density=0.5
minScale=0.8
maxScale=1.2
minDistance=0
```

`kind` is `terrain`, `scatter` or `world_channels`. See [typed interactions](editor_brush_interactions.md) for channel operations. Fields are validated before a
preset applies. For terrain `operation` is 0 Raise, 1 Lower, 2 Flatten,
3 Smooth and 4 Rake. For scatter, `density` controls the graph Density node,
`minScale/maxScale` control the Transform node and `minDistance`
controls the Spacing node. Other fields describe the brush shape.
There is one editable file per named preset.

## Manual verification

1. Create a terrain, load Soft Sculpt, paint a stroke, check spacing,
   flatten/smooth, Undo/Redo and save/reopen.
2. Open a Placement Graph, load Dense Foliage, enable scatter paint and
   paint/erase over a grid or bound terrain; verify that the point
   count responds to density coverage.
3. Verify a second graph's stamps are independent, then save and reopen
   the `.tour`.
4. Test perspective and orthographic viewports, visible mesh depth, empty
   sky and rapid pen strokes. Empty sky does not stamp. Profile the
   depth sample and 256x256 mask rebuild at high stamp counts.
5. Confirm GPU placement upload and evaluation parity in the runtime
   integration. The editor's placement preview is CPU-generated.
