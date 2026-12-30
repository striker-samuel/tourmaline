# Lighting tile diagnostics in the editor

The **View > Light tile diagnostics (Live Lit)** menu exposes the
retained deferred-shadow tile visualizers through the editor's borrowed-world
`WorldRenderer`. These diagnose the tile lists fed by the Forward+ light
set, without reproducing culling or inventing light counts in the editor.

## Look through a light

Select a point or spot in the Outliner and check **Look through light in clay**
in the Inspector, or choose **View > Dual view / Look through light**. The
left camera remains under your control. Move or rotate the light with the
gizmo or its transform fields. A spotlight uses its emission direction,
twice the outer half-angle and two cone guides. Point lights offer six
90-degree cube faces, initially looking down. Range limits the far plane,
with a 1000 m preview for unbounded lights.

The square right pane is a positioning aid. It uses frustum-culled meshes,
a matte material, basic cutouts and a local 97 by 97 heightfield grid.
It omits expensive effects, displaced detail, procedural draws and shadows.
Use the main view to judge illumination. This layout also works in a
regular editor build with the diagnostic shaders disabled.

## Build and use the overlay

The editor, engine and shaders must use matching definitions. Debug builds
enable diagnostics automatically. Add `-DTOURMALINE_DS_VIZ=ON` to an optimized
Ninja build in a separate directory and rebuild Editor and its shaders.
The shipping profile forces this option off.

1. Choose **View > Light tile diagnostics (Live Lit) > Lighting cost**.
   The legend shows how many lights survived in each 8 by 8 render-pixel
   tile. Adjust **Heat ceiling**, enable decimal glyphs, or turn off
   **Overlay on lit** for an opaque view. Magenta corners flag counts
   above the ceiling. Occupancy measures list length, not milliseconds.
2. Select a dynamic light and choose **Affected tiles**. A yellow contour
   surrounds its final list membership. A listed light may be completely
   shadowed. Use **Visibility** to inspect shadow visibility separately.
   White means visible, black means shadowed, dark blue means absent.
3. **CPU readback** defaults to off. Enable it for the tile under the
   pointer, frame number and age, statistics and **Pin baseline**. A
   resolved light can cover zero tiles. An unavailable light has no
   percentage. Totals include empty tiles and partial edges.
4. Pin, edit the light range, angle or transform, then select **Compare**.
   Green plus marks show added tiles, orange minus marks show lost tiles
   and blue equals marks show retained tiles. **Clear** or disabling
   readback drops the baseline. Camera, light identity, pipeline and size
   changes also invalidate it. Scene motion and temporal jitter can affect
   boundary tiles even with a fixed unjittered camera.
5. **Performance** independently enables retired GPU timestamps, with
   median and p95 over the last 120 frames. Camera motion keeps the timing
   window except in Compare mode, which requires a fixed camera.
   Changes to lighting, viewport resolution or pipeline settings reset it.
   **Procedural passes** narrows the list to terrain, placement and the
   shared main and shadow passes. The shared passes include other geometry.
   Check Trees, Cards, Opaque and Scatter above the list to see which paths
   the camera selected for the last timed frame. Hover over each label for
   layer counts. Mixed means some layers used task/mesh and others used
   indexed draws. Off means no layer of that kind was active. Counts are
   taken before GPU culling, so they cannot tell you how many trees survived.
   Each row adds repeated intervals with the same name within a frame before
   computing percentiles. Overlapping pass intervals do not sum to frame time.
   Confirm a change with diagnostics off.
6. Close the panel or choose **Off**. These controls are session-only.
   Only authored light changes affect undo and scene serialization.

### How it works

The renderer follows the selected light through the phase-1 sort. The
inspector identifies the authored node and current sorted index separately.
The original **Manual inspection** submenu still accepts a sorted index
for cull stage, list membership and visibility. It also exposes the
approximate, accurate, final and difference views.

The active report reads phase-2/3 telemetry and final lists in a compute
pass, packing three counts and membership into one word per tile. The
color pass uses current GPU data, including the contour. The default path
keeps those words on the GPU. The optional CPU path uses host-cached
storage, publishes writes to the host and samples only an already retired
flight. No download submission or blocking wait occurs in the panel.
A pinned comparison uploads one bit per tile per flight. Stale results
are discarded. Off removes the observer and uses the clean phase-2/3
variants without the report or overlay passes.

See the [acceptance cases and measurements](editor_lighting_cost_proposal.md)
and [editor TCP protocol](editor_tcp.md).

## Checking a moving light with a stationary camera

A spotlight uses the same perspective cone for the clay view and shadow
depth. The shadow lookup reconstructs distance from perspective depth.
Each assigned spot tile or point face starts with fresh depth or EVSM
moments when its casters are redrawn. A stationary sun and camera say
nothing about a local light's pose, its casters or its atlas assignment.

For a quick check, face a spot towards a wall, keep the main camera still,
then rotate the light away. The affected footprint should cover the lit
wall and then disappear. In a 1920 × 1080 editor replay with a wall 5 m
away, 9 m range and 29° outer half-angle, the corrected footprint covered
1,215 tiles (previously 120) and dropped to zero on reversal. These counts
depend on the viewport and scene. The center tile retained all three
candidate lights after the shadow test. Only enable CPU statistics if you
need to inspect the numbers or pin a comparison.

## Limits and safeguards

- Requires the **deferred-shadow** pipeline (the original DS debug buffer
  producers); it is not a visualization of the separate classic Forward+
  fallback tile list used when DS is disabled.
- Requires the editor's **Live Lit** view, which uses the full
  `WorldRenderer`, not the legacy editor preview shader.
- Baked irradiance takes precedence over tile diagnostics.
- Counts are **light-list occupancy / culling diagnostics**, not a
  GPU-time cost estimator. Measure performance separately with the
  benchmark harness and GPU profiling.
