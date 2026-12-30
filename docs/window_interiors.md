# Window interiors

Use this for opaque facade panes seen from the street. Each pane shades a
virtual room with a baked look in daylight and after dark. A single material
can cover a grid of rooms. The window stays at facade depth.

## Bake

1. Import a furnished room model to derive its `.geometry` file. Arrange
   the model so +X points right, +Y points up and +Z runs from the window
   into the room. Keep glass out of the capture. A roughly cubic shell
   with props close to the walls gives the most convincing parallax.
2. Build the `CubemapBaker` target. Install Pillow and NumPy for Python.
   Place a capture at the center of each room in model coordinates.
   For two rooms centered four units apart, run the following command
   from the project root with the baker on PATH.

```sh
python tools/window_interiors.py --geometry models/rooms/rooms.geometry --room 0 1.5 0 --room 4 1.5 0 --size 256 --out content/textures/windows.png
```

Use `--baker PATH` for a local executable and `--content-dir PATH` to
change the source root. Each point runs the existing tracer twice with
the same position and orientation. Day uses sun 10000 and sky 600.
Night uses sun 0 and sky 3. Include emissive geometry for illuminated
rooms. This preset does not turn individual lamps on or off.

For different props, lamp states or light levels, render matched pairs
separately with CubemapBaker and supply the float KTX2 files from
`gi/cubemaps`. Repeat a path for a time-independent room.

```sh
python tools/window_interiors.py --pair office.ktx2 office_night.ktx2 --pair loft.ktx2 loft_night.ktx2 --white 600 --out content/textures/windows.png
```

Packing reads level zero only. The tool expects native uncompressed
RGBA32F cubes, equal power-of-two sizes from 4 to 1024 and at most
8192 output rows of pixels. It clips radiance to [0, white], divides
by white and encodes sRGB. Keep the same white level across the set.
If highlights flatten, increase white and raise emissive strength to
compensate. This LDR approximation loses some low-light detail.

## Author and preview

- Import the PNG as an sRGB color texture. Preserve its dimensions and
  enable mip generation. Assign it to **Emissive** in the material panel.
  Enable **Window interior**. Start with white emission and strength 1
  for a normalized preview. Strength equal to the chosen white level
  restores the unclipped radiance scale before glass attenuation.
- Use dark, nonmetallic, single-layer opaque StandardLit glass with low
  roughness. Keep frames and mullions on another material. Disable far
  vertex lighting for these panes. Use outward normals, valid tangents,
  U right, V down and one full UV tile per room. Offset successive panes
  by whole tiles. Reusing the same 0–1 UVs repeats the first room.
- Scrub the editor sun elevation or App's Atmosphere time of day.
  The lookup follows the sun even when the clock is stopped. No GI or
  reflection pair is required. Save, recook and check the packed scene.
  The equivalent tour override for material 7 with its texture assigned is
  `setMatAttr -m 7 -at windowInterior -v 1`. Set it to 0 and restore
  the original emissive texture to remove the effect.

## Sampling contract and cost

Each variant has two rows, day then night. Each row has six square faces
in Vulkan order (+X, −X, +Y, −Y, +Z, −Z). The shader infers the variant
count from height divided by twice the face size. A hash of floor(UV)
chooses the same pair for both endpoints. Reordering pairs or changing
the count changes the assignment.

The fragment starts at (2u−1, 1−2v, −1) within its tile. Transform the
eye-to-pane ray into the orthonormal pane basis. Intersect the first
outgoing plane of the unit box and sample along the vector from the
center to that hit. This shifts apparent wall depth as the camera moves.
Only the box has correct parallax. Furniture is painted onto its faces.
The method cannot reveal occluded objects, transmit exterior geometry,
cast interior shadows or change depth, silhouettes or collision.

A smoothstep on sun Y between sin(−6°) and sin(8°) blends linear samples.
A Schlick transmission term with F0 0.04 fades the room at grazing angles.
Exterior direct lighting, reflections and fog stay in the shared lit path.
The atlas occupies the existing emissive slot. At 256 pixels per face,
one pair takes 3 MiB as RGBA8 before mips, about 4 MiB with a full chain.
Expect a dimension query and one lookup at endpoints or two in twilight.
These are source-level estimates. Profile actual GPU cost on target hardware.

Mip selection estimates footprint from continuous facade UVs, rounds to
one level and clamps inside each face by half a mip texel. It excludes
the smallest cross-face levels. Check for seams, popping and shimmer at
distance and oblique angles. Filtering is approximate near box edges.

## Acceptance checks

| Setup | Expected result |
| --- | --- |
| Put an arrow and a different color on each wall | A centered frontal view sees +Z upright. Move the camera right to reveal more of −X. Move above to see the floor. |
| Pan across a grid including negative UV cells | A pane keeps its variant during motion and time changes. No adjacent row appears along its edges. |
| Compare fixed exposures at −6°, 0° and 8° | Night, blended and day respectively. The same room stays selected without reflection probes. |
| Clear the emissive slot or set strength to zero | No interior emission. The editor displays a setup hint. |
| Toggle, undo, redo, save and reopen | The flag round-trips independently of contact shadows and other material flags. |
| Rebuild App shaders and compare before/after captures | Check direct, mesh and masked lit draws. Unflagged emission and layered surfaces retain their prior appearance. |
| Compare a facade at noon and twilight | Record GPU time and texture memory at fixed resolution and camera, including the disabled baseline. |
