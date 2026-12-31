# Virtual directional shadow maps

Open **Quality → Shadows → Directional maps** in App, or **View → Viewport settings → Shadows → Shadow maps** in the editor. The default is **Cascades**. Virtual modes require raster sun shadows with PCF. Ray-traced sun shadows and EVSM take priority. Spot and point lights retain their own atlas.

| Startup variable | Values | Effect |
| --- | --- | --- |
| `TOURMALINE_SHADOW_MAPS` | `cascades`, `camera`, `feedback` | Four depth splits, camera-selected pages, or depth-feedback pages |
| `TOURMALINE_SHADOW_PAGE_METRES` | 8–256, default 40 | Width of a detail page on the light plane. Smaller values give more detail over less area. |
| `TOURMALINE_CINEMATIC_SHADOWS` | 0 or 1 | Opt into 2048 px directional tiles, 360 m reach, 10% end fade, 1 px shadow LOD budget and 1024 px local tiles. Allow up to 16 spots and 12 point faces within 280 m. |
| `TOURMALINE_SHADOW_CACHE` | 0 or 1, default 1 | Allow reuse of unchanged static depth tiles. Setting 0 still retains the address table. |

A camera driver can call `WorldRenderer::SetShadowPageWidth` on a shot boundary. The focal plane of an active cinematic lens anchors the camera selection. The editor accepts [preview shadows](editor_tcp.md) commands. These controls affect the viewport and leave the authored world untouched.

## Addressing and eviction

The PCF atlas has a fixed physical cost of four depth tiles. Three contain independently addressed detail pages. The fourth fits the entire camera frustum to the configured shadow distance. A miss, a tile in transition or an invalid fine projection samples this root. Volumetrics use the root directly. Width changes and lighting cuts discard incompatible mappings. The physical atlas only resizes when the tile resolution changes.

World positions project onto two light-space axes. Signed integer cell coordinates identify pages across camera movement. Each tile reserves 1/32 of its width at both edges. At 2048 px the useful extent is 1920 texels, giving approximately 1.46 cm per texel at 28 m and 4.17 cm at 80 m. Neighbours share aligned texels. The receiver combines coverage weights in the overlap before sampling a single detail tile. The atlas transform, bias, texel-density LOD and caster frustum all use the same guarded projection.

Camera mode ranks pages around the focus without requesting GPU feedback. Feedback mode adds a workgroup to the depth statistics pass. It projects 64 × 64 depth samples into a 16 × 16 moving window, skips sky and depths beyond the root range, then appends 1 KiB of counts to the asynchronous statistics download. A CPU allocator ranks those counts with a small focus prior and an 18% retention bonus. It preserves physical tile assignments on hits and fades replacements through the root. A cut, change of basis or pitch, expired ticket or large window shift prevents stale feedback from driving allocation. The camera policy covers cold frames or unavailable feedback.

## Verification

- Use F4 to inspect physical tiles and the coarse fallback. The shadow statistics show signed keys and transition weights.
- The `[ShadowPages]` log gives retained page count, detailed receiver samples over in-window samples and the actual depth reuse mask. The sample ratio excludes sky, distant receivers and positions outside the histogram. It is not a full-screen quality metric.
- On a static GPU scene, verify `depthReuse=0xf` after settling. Test a camera cut and changing sun independently. Camera cuts force a redraw. Wind, skinning, procedural casters, incomplete GPU draws and changing scene revisions invalidate depth conservatively. A resident page can be redrawn every frame.
- For a visual comparison keep lens, light, exposure, temporal history and resolution fixed. Check thin railings, distant lamps, transitions across page boundaries and the first visible frame of each cut. Keep the shared pipeline cache enabled and separate first-use from repeat timings.

## Local shadow priority and partial cubes

Select a point light in the Inspector, enable **Shadows**, then use **Shadow faces**.
The axes are in world space. A lamp fixed against a ceiling can skip +Y.
A wall fixture can also skip the side facing into the wall. Disabled faces still
light surfaces, but they cast no map shadows. Avoid disabling a face with
visible receivers or its cube boundary can show a hard seam.

In a tour, `setLightAttr -n 7 -at shadowFaces -v 59;` selects every face except
+Y. The six enabled bits run from +X, -X, +Y, -Y, +Z to -Z in ascending
order. A value of 63 enables all faces by default. Zero requests no tiles and
leaves the independent shadow switch unchanged.

Each frame the renderer rejects out-of-range and offscreen influence spheres,
then ranks candidates by intensity, projected radius and distance. Spot
ranking also accounts for cone width. An eligible light only wins if its
entire authored request fits. A lower-ranked, smaller request can use the
remaining slots. The atlas holds 16 spots and 12 point faces, which fit two
complete cubes or three four-face lights. The point count control is a
separate upper bound. Inspect the allocated face count in the shadow stats.

At 128 volumetric steps the march evaluates local lights at every sample
to preserve narrow beams. Lower step budgets retain the 3 m refresh interval.
