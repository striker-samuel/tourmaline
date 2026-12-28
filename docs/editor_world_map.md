# World Map in the viewer and editor

Press **C** in the viewer to toggle the map. Press **I** to release the
mouse for UI interaction. In the editor, **C** opens or hides the dock in
Layout, Lighting and Profile modes. In Test mode **C** still cooks a pak.
Use **View > Panels > World Map** or the command palette in any mode.

The map looks down on world XZ. East is +X and north is −Z. The position
readout follows the pointer inside the map and the active camera outside
it. **H** is ground elevation in metres and appears only inside a heightfield.
The camera marker shows heading. The wedge is a direction guide, not the
actual frustum. The scale bar switches between metres and kilometres.

## Navigate and measure

- **Fit** frames the terrain. Without terrain the viewer fits the scene
  and the editor fits the origin grid. **Local** shows up to 2 km around
  the active camera. **Follow** keeps the camera centered as it moves.
- Drag to pan and stop following. Zoom with the wheel around the cursor
  or, while following, around the camera. Middle and right drag also work
  while sculpting.
- **Go to** centers the map on coordinates, the camera, a pin, or a named
  environment zone. Pick a zone to frame its footprint. Hover its center
  for priority, fog density and feather distance. Arrows mark unbounded
  horizontal faces. Small footprints show their names as you zoom in.
- **Pin** places one marker and shows horizontal distance from the camera.
  **Go to > Copy XZ** copies its coordinates.
- **Ruler** measures straight-line XZ distance between two clicks. With
  both points on terrain, **dY** shows end height minus start height.
  The next click starts a new measurement. **Clear** removes both tools'
  marks. These are local annotations and do not modify scene data.
- **Layers** controls grid, relief, contours, zones and camera. The map
  resamples the visible terrain using at most 161 × 161 shared vertices.
  Contours adapt to the sampled height range. This is an overview, so
  fine features may disappear at a distance. Zoom in for a closer look.

Relief is lit from the northwest. Without overlays, low ground is dark teal,
middle elevations green and high ground sandstone. On the ecotope overlay,
teal indicates the base, gold heath and indigo wet ground. Mixed weights
blend these colors. The display palette leaves authored channel values intact.

## Viewer

In **Navigate**, click to relocate the camera without changing heading.
Altitude stays fixed unless the destination needs more clearance above
terrain or water. A drag never requests a teleport. **Go to > Teleport
camera above center** places the camera over the middle of the map.

For the [Bistro valley](bistro_terrain.md), use **Local** or **Go to >
Environment zones**. Water uses the configured plane height and the
terrain underneath it. **Layers > Ecotopes** reads the placement paint
on supported terrain. Ochre is heath, teal is wetland and green is meadow.
The site weight is the green paint channel used for procedural placement.
Cyan rectangles mark published placement tiles, independently of scene
page residency. They do not imply a building at every candidate site.

**Layers** also contains the GI, light, WorldFields, partition and
scene streaming overlays. Fog heat shows the procedural reference only.
**Stats** reports diagnostic counts and residency. **Layers > Reset world**
requests a restream when the scene page streamer is present.

## Editor

In **Navigate**, click a light, camera, cubemap or zone center to select
its node. The selected node has a gold ring. Use **Go to > Selection** to
find it. Click open space to move the active viewport's orbit target.
A viewport looking through a scene camera or spotlight stays locked.

Selecting a terrain in the outliner follows its group. The terrain combo
also selects the group. Gold tile borders use the actual shared height
samples. The close grid uses the editor grid settings independently of
the viewport ground-grid toggle. The regional grid uses metric divisions.

The **Scene** tab shows the attached terrain and lets you **Paint** it.
Choose Raise, Lower, Flatten, Smooth, Rake, Scatter or Erase scatter.
**Preset...** shares the [3D brush settings](brush_presets.md), including
tip, pressure response and spacing. A selected procedural terrain group
can also be sculpted. The **Ecotopes** tab edits
[world-channel source data](world_channel_painting.md). Use Esc to cancel
a stroke. Undo, redo and save follow the focused painting surface.

## Live relief

The map caches contour endpoints in world coordinates. Moving the window
reprojects them. A local height edit updates the changed samples and a
one-sample border for shading. The map recalculates the elevation range
so removing the highest point also updates contour spacing. Paint that
only changes color reuses the heights and contours. The map and the 3D
renderer track their changes independently.

## Validation

Run `ctest --test-dir out/build/x64-Release -R world_map --output-on-failure`
after building `WorldMapTests` and `WorldMapCanvasTests`. The latter drives
ImGui frames without a window or GPU. For interactive acceptance, check
docking and scaling, navigate with a bound camera, then paint across an
uneven tile boundary and verify undo, redo and scene reload. The normal
scene screenshot export excludes UI overlays.
