# Indexed ecotope painting

The [Highlands island field guide](highlands_biomes.md) shows how the sample
combines woodland colour rows with ground, water and plant placement.

Open the terrain in **World Channels** or **World Map**. Expand **Ecotope
table** to add and name a row. Its numeric index stays stable when the name
or surface mix changes. Choose one row or enable **Blend rows**, select a
second and set the proportion of the second row. The brush weight and flow
control how much of that mixture the stroke applies. A preset can store the
two indices and blend. Indices belong to the current terrain, so choose
another row if a preset refers to a missing entry.

## What the table controls

A new table starts empty. Add up to 32 rows. Each row assigns Red and
Blue weights in bytes with a combined maximum of 255. Base takes the
remainder. The ground, grass, simulation, water and
shallow-water banks in World palette define responses for those three
components. Two named rows can share their surface response and still have
distinct painted identities. A change to a row's surface mix invalidates
the live mask tiles using it. Density and solid coverage remain separate
brush channels. Preconverted meshes such as the forest demo keep the
pigmentation authored at conversion.

At each source texel, paint keeps the four strongest contributors and
normalizes their weights to the painted coverage. The remainder reveals
the underlying imported mask. Smooth accumulates by ID across tile edges.
The eyedropper selects the strongest two painted rows, or the underlying
surface mix on an unpainted sample. Undo, redo, restore and cancel operate
on the paint, including the IDs. Table edits are document settings and
persist with **Save source**. They are independent of stroke undo.

## Storage and cooking

Use **Source mask bindings** to assign a row to each imported component
for placement. Leave a component unbound to omit its placement dependencies.
Bindings have no effect on painted IDs or material blending.

`ecotopes.bin` contains the ECO2 table and painted tiles in row-major
order. Its little-endian header holds the four magic bytes, tile count per
axis and tile side as uint32, then the row count as a byte. Three more
bytes give the Base, Red and Blue row IDs in order, with 255 for unbound.
Each row has a
byte-length UTF-8 name (1 to 255 bytes) followed by Red and Blue.
Every tile starts with a uint32 texel count. Zero skips the tile.
Nonempty tiles hold runs with uint32 length, four byte indices and four
byte weights. The editor verifies the file before replacing it and refuses
to overwrite external changes.

The cooker retains this data in `terrain/ecotopes`. The editor and cooker
both resolve the indices into surface weights before channel resampling.
The ordinary mask remains the GPU input, so bilinear filtering and lower
resolutions operate on continuous weights. A terrain without a paint
layer uses its imported masks.

## Placement collections and streaming

A terrain folder may include `ecotopes.placement`. Each rule names the
contributing palette indices and one or more mesh URIs. For example,

```text
ecotopes1
rule "Ridge forest" 3 4 5
canopy "content/models/Woodland/Woodland.geometry#mesh.0/prim.0"
rule "Ground cover" 4 5
placed "content/models/Woodland/Woodland.geometry#mesh.8/prim.0"
```

- `placed` restricts membership to tiles touched by the transformed mesh bounds.
- `scatter` adds a dependency throughout the matching habitat.
- `canopy` also registers a species in the GPU heightfield layer. Up to eight
  static single-surface prototypes share one masked atlas. Their order defines
  species identity. The green mask contains authored acceptance probability.
  Keep this channel clear outside the intended habitat. Rule membership
  controls asset requests, while the density field controls spawning.

The cooker collects all contributors before resampling, including partially
covered base rows. It writes one ECC2 table at `terrain/collections`, with
indices into a shared dictionary of mesh, LOD, material and texture URIs.
Project loads join these to registry IDs where available. Recook terrain
after changing a palette, rule, paint layer or dependency.

At runtime the requested area leads the camera by up to one terrain block.
Half a block of exit hysteresis and reference counts keep shared assets
active across handoffs. Terrain demand can use spare texture upload capacity
and prefetch deferred mesh LODs through the pager. Releasing a hint leaves
eviction to the streamer. Base scene geometry remains resident.

## Octahedral canopy impostors

For raster LODs, supply one line per species with three mesh URIs in
close, reduced and octahedral order. Use this form for every species in
the palette. Keep matching pivots and silhouettes across each pair of
solid meshes. All solid meshes share a masked material. The last tier has
its own shared masked material.

```text
ecotopes1
rule "Ridge forest" 3 4 5
canopy "models/Trees/Trees.geometry#mesh.0/prim.0" "models/Trees/Trees.geometry#mesh.8/prim.0" "models/Trees/Trees_Octahedral.geometry#mesh.0/prim.0"
```

For a library with eight close prototypes followed by eight reduced
prototypes, run the following command and include both generated geometry
sources in the scene as resident prototypes.

```text
Import Trees.gltf --meshlets on --lods on --raster-impostor octahedral --raster-impostor-count 8 --raster-impostor-res 96
```

The importer captures each selected rigid mesh in local space from a
13 × 13 full-sphere octahedral grid. It writes the sibling
`Trees_Octahedral.gltf`, binary and atlas files, then derives
`Trees_Octahedral.geometry`. The baker fits a trapezoid around the union
of the 169 alpha masks with 2.5 texels of padding. A second trapezoid
shares the middle row only when it reduces both covered area and estimated
2×2 pixel group work on a 16-pixel tree. The estimate charges each
triangle for its edges, including both sides of each interior seam.
The baker makes the choice once. The two or four triangles have no
centre vertex. Slopes and base widths are bounded to keep the tips broad.

The placement vertex shader recovers the pivot from the UV signs,
the widest row in vertex colour R and the row bit in G. Each row packs
its left and right extents in BA as two UNORM8 values. UV magnitudes
carry radius and page layout. When neighbouring captures roll relative
to one another, the shader widens the rows together. Seven bits in G
store conservative radial bounds for three sets of steep views around
both poles. These let the shader cap the expansion when all contributing
views fit inside a smaller square. The disk test still rejects texels
outside the capture. This format needs the placement
renderer. `--impostor on` independently requests a ray-tracing proxy.

The count selects the first 1–16 source meshes, defaulting to all.
Resolution is 32–256 pixels per view, subject to the atlas allocation
limit. Use static opaque or alpha-tested geometry with UV0.
The cooker includes the extra palette IDs in a CLD1 section of the
ecotope table. Only the original species affect placement or collision.
Each view bins the same instances by distance and scale. At unit scale,
a 10 m blend begins between 45 and 53 m, followed by a 36 m blend into
the card beginning between 192 and 224 m. Stable per-instance variation
spreads the changes across a stand. During a blend both draws reference
the same persistent slot and apply complementary screen-space masks in
the depth, G-buffer, shadow and lit passes. Each card blends the three
directions of an octahedral grid triangle for the camera, mirror or
directional shadow. A screen-space threshold selects one of the three
captures per 2 × 2 pixel quad so mip derivatives stay within a view. The maps share the choice, orientation and texture
footprint. The baked vegetation occlusion accounts for the sky blocked
by higher branches. The live sun and shadow cascades still light the card.

Committed GPU placement layers request their shared textures through
the normal streaming budget, including the separate octahedral material.
Hidden prototype positions give no indication of where the GPU placed
the trees. Allowing the opacity atlas to fall back to its last two mips
merges unrelated views and can erase an entire stand on a camera cut.

Island development previews and probe sweeps temporarily use a 1,280 MiB
texture pool (1,120 MiB working set). Set `TOURMALINE_MEM_TEXTURE_MB=1024`
to check the normal 8 GiB configuration. The override lives in the island
tools and is never serialized into the map.

Prepare the local island library with the following command. The source
directory contains the six bough atlas archives listed in `BOUGHS` and
the `qgpj12` heath atlas. The optional thickets also use `qicjD2` and
`qifhY2` along with two scans shared with the trees. The scan directory contains the extracted
`Tree_qkduW_8K_3d_ms/Aset_qkduW_LOD0.obj` with its original UVs and the
matching albedo, cavity, roughness and displacement JPGs. For `--meadow`
also supply the
`olcfP2`, `okqoB2`, `pbnlo2` and `qhetk2` grass atlases.

```text
python tools/island_trees.py --source <atlas-zips> --scans <extracted> --library <library> --meadow
```

The existing island library supplies the bark maps under
`sources/bark_brown_02`. Run `forest_descent.py` with `--scanned-trees` and
`--library` to generate both geometry sources, the placement rules and the
corresponding capture inputs. `--canopy-roundness` controls the baked
normal blend from 0 (individual sprigs) to 1 (the default, with a large
ellipsoid per crown and a smaller sphere per fork). Both mesh tiers
evaluate their corner normals on the same curved reference. The far normal atlas
stores signed object-space XYZ remapped to RGB, so its blue channel must
survive texture conversion. Regenerate older raster atlases before use.
The branch and trunk meshes keep their own surface normals.

Each `BOUGHS` entry in `tools/island_trees.py` records a stem attachment
as UV coordinates in the final atlas cell, measured from the top left.
Measure this point after cropping and rotating a replacement scan.
Keep it inside the opaque stem at the 0.41 cutout threshold. The cooker
accounts for the texture gutter and card fold when it places the stem on
the twig. The reduced tier uses a flat card with the same attachment.
Branch UVs follow circumference and arc length, with repeats at existing
rings. The scanned root supplies the whole flare at the base of the tree.

Use `--roads` with a route containing `verges` for optional meadow patches.
The `bankRelief` control eases higher cuts into longer slopes. A route's
`landmarks` array contains entries of the form
`[kind, station, side, scale, verticalStretch, yaw, prototype]`.
Choose `roadrock`, `roadwall`, `roadlog`, `roadheath`, `roadtuft`
or `brushwood`. Station is horizontal distance along the road in metres. Side is a
signed offset in metres, positive to the right. Yaw is relative to the
tangent in radians. The optional last field selects a prototype by its
file stem within that family's palette. A missing or ambiguous name
stops the cook. Omit it for deterministic procedural choice.
Routes four metres wide or wider with wheel track strength above 0.5
also grow short tufts between the tracks. Crossings and camp clearings
stay open. Each route can supply optional `groves` as a list of
`[worldX, worldZ, radiusMetres]` circles with radii from 1 to 80 m.
Woodland pockets follow the forest and sand paint at each final position.
They preserve road clearance, water margins and the descent corridor.

Use a route's optional `earthworks` array to shape the shoulders. Each
entry is `[station, side, alongRadius, acrossRadius, lift, yaw]`. For example,
`[20, -23, 35, 21, 6, 0.3]` raises a bank six metres on the left. Negative
lift cuts a hollow. The two radii must be at least 12 m. The outer reach
from the road is limited to 112 m and lift to 40% of the smaller radius.
Brush strokes add together before height quantisation. They fade at the
sea, protected watercourses, roads and camp pads.

To plant trees, add `copses` to a route. Each stroke uses
`[worldX, worldZ, radiusMetres, density]` with a radius from 8 to 256 m
and density from 0 to 1. Strokes feather into the existing canopy mask.
The highest probability wins where strokes overlap. The island cook
then applies the wetland, slope, sand and road exclusions. The GPU
chooses tree species and positions from this mask. Use `groves` where
you also want dense undergrowth on the forest floor.

The `Brushwood` material packs four leaf sprays. Eight shrub forms
share it, with upright stems toward the centre and bowed outer branches.
The smaller `MoorGrass` patches mix short blades with taller seed heads.
The cook groups the six grass shapes into three pairs. Canopy density
favours greener clumps, sand favours straw, and a continuous field breaks
up their boundaries. All three pigments use the same material. A named
landmark retains its chosen prototype.
Both use static mesh instances along planted road sections and in groves.
The separate wind-driven grass layer follows the terrain at the camera.
For the extended four-family sprite atlas the island cook adjusts
the stock surface graph. An edited graph keeps its authored settings.

| Control | Effect on upright grass cards |
| --- | --- |
| `TerrainScatter.density` (linked to `grassCover`) | Paint-weighted acceptance of roots within the patch, from 0 to 4. |
| `GpuMeshInstances.cardDensity` | Number of distinct sites, from 1× (up to 11 clumps per batch) to 6× (up to 64). Each clump is a pair of crossed cards. |
| `GpuMeshInstances.meadowPockets` | Fills suitable openings near existing colonies with short fans, from 0 to 1 in 15 steps. Requires the extended atlas and the island snow line. |
| `bladeScale` and `width` | Size of the plant at each accepted root. |

The editor and the game share the same procedural graph. Adjust
`cardDensity` on an existing grass renderer to increase the root budget.
The default is 1×. Extra sites reuse the 64 reserved ordinals in each
batch. Seeded positions stay fixed as density changes. Higher values
increase vertex work and alpha overdraw. They do not affect rigid meshes,
folded litter, shoreline foam or blade-only fallback geometry.

The island cook fits the leaf, heath, bush and grass meshes to their
opacity maps with `tools/foliage_fit.py`. Each cut encloses the alpha
mask, including detached tips and a filtering margin. It clips each
fold separately. The triangulator maximises the worst combination of
triangle area and shape, then checks the result in 3D. A poor fit keeps
the original grid. The planting depth always uses the uncut height.
The smaller tree tier favours cuts that keep the same triangle count.
The reported area saving is measured on the source geometry before
automatic simplification. It does not measure pixel shader invocations.
The wind-driven layer fits two triangles per plane at load time. For
each 512-pixel cell in a 2×2 or 4×4 atlas, the renderer finds the left,
right and upper margins at alpha 32/255. It retains six texels of
padding and rounds insets down. The base stays planted. Cropping
preserves the original plane, UVs, slope, colour gradient and wind bend.
The width-to-height ratio stays between 5/8 and 1 times the original.
The camera-facing octahedral impostor uses a separate mesh.

The close-up fade on woody shrubs uses the glTF node property
`smvk.ditherCloseup`. Import stores it in bit 1 of the second node flag
byte in `.geometry`, alongside lightmap exclusion in bit 0. Static export
copies the inherited value onto each detached child. Reimport the source
and repack to pick up the flags. Earlier island packages lack this metadata.
Tagged, backlit alpha cutouts fade from 20 to 52 cm at the fragment.
Other tagged materials keep the 0.5 to 3 m fade.

For finer cracks in the dirt tile, add `FinesAlbedo.jpg`,
`FinesAO.jpg` and `FinesRoughness.jpg` from the same soil scan to
`ground/road` in the island library. The atlas and geometry data stay
local to that project.

## Vegetation cutouts

The island cooker runs [CutoutMips](agent_cli_tools.md#vegetation-alpha-coverage)
on generated plant base textures at the material cutoff. Each leaf spray
and each view of an octahedral impostor gets its own coverage target. The
impostor importer writes the filtered colour atlas as
`Trees_Octahedral.coverage.ktx2` and keeps the PNG for inspection.

Pass `--grass-coverage-min-cell 4` to `tools/forest_descent.py` when
cooking the scanned island. This controls the wind-driven atlas and the
grass mesh cutouts, including moor grass and bank tufts. The value is
the smallest **cell** side in texels to correct. Choose 0 to disable or
1 to include the last independent cell. A value of 4 stops at a 16×16
mip of a 4×4 atlas, or an 8×8 mip of a 2×2 atlas. This leaves mesh fitting
and each material's alpha test unchanged. The wind-driven grass uses
0.38 and the static moor grass uses 0.41.

The moor grass cards share upward-facing normals across a tuft. For
these cards the glTF material sets
`extensions.SMVK_materials_translucency.keepBackfaceNormals` to `true`.
The importer preserves the flag in the material asset. Both lighting
and the G-buffer keep those normals on the back of each card. Ordinary
two-sided materials still reverse their normals on the back face.

At launch, `TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE` selects an optional
square R8 mask for grass cutouts. Set it to 64, 128, 256, 512 or 1024.
Zero or unset keeps the original RGBA fetch. The size is for the whole
atlas. At 256 the extra texture stores 87,381 bytes including mips. The
renderer extracts the exact alpha mip tail during terrain upload. Close
views that need finer mips sample RGBA. In the compact range the
depth-only shader reads just R8. The G-buffer prepass and main pass
test R8 before fetching the colour for surviving fragments. This costs
one extra descriptor and leaves the full colour atlas resident.
Check performance on the target GPU and inspect moving grass with AA on.


## Live placement layers

Register host layers with `WorldRenderer::AddGpuPlacementRuntime` before
attachment. A renderer accepts up to eight layers and 128 total resident tile
slots. Each owns its seed table, radius, provider, per-view visibility and
indirect commands. The renderer shares shader programs between compatible
draws. The caller owns the runtime and backing layers until detach. Check
the return value for invalid, duplicate, late or over-budget registrations.
A terrain can supply both a canopy palette and a spline layer.

`engine/shaders/placement_shared.hlsl.h` supplies stable identity, channel
random numbers, stratified positions, density acceptance, species and scale
to HLSL and C++. `QueryCanopy` samples the corresponding harvested CPU
window for a bounded XZ rectangle. Its static cylinders are independent of
camera visibility and GPU append order. The Vulkan placement suite splits
a tile into two CPU requests and matches the union against GPU readback.

## Forest edges

To favour a different species mix in sparse woodland, put an optional
`canopyEdgeMix` after the corresponding `canopyMix` in `ecotopes.placement`.
For a palette with exactly two canopy species, both allowed on row 5,
try the following after declaring the meshes.

```text
canopyMix 5 90 1 7
canopyEdgeMix 5 64 192 7 1
```

The edge directive takes the row, lower and upper green bytes and one
ticket count per species in mesh order. The bounds must increase within
0–255. Tickets range from 0 to 7, with at least one positive entry.
The original tint remains 90. At or below 64 the relative weights are
7 to 1. At or above 192 they are 1 to 7. Between them the cooker
linearly blends normalized distributions per painted texel, then averages
and packs each 8 × 8 stand. A uniform green value of 128 gives equal odds.

A sparse interior can look like an edge. Start with one row and check
the result on slopes, around rocks and along roads. The editor and cooker
use the resolved source green byte before mask filtering. Only painted
rows participate. Changing the recipe alone leaves candidate positions,
acceptance and scale intact, but a different species may have a wider
collision shape. Reload the rules for preview and recook before packaging.
Existing stand words and the GPU path are unchanged.

To check a recipe change, cook the same island twice with identical masks.
Pass the unmodified package last. Run this from the build directory.

```text
PlacementGpuTests --bench-canopy content/shaders/placement_hf_tile.cs.hlsl.spv edges.pak original.pak
```

The optional control uses the same 64 tiles as the GPU comparison. It
rejects changes in accepted IDs, roots, scales and stand tint. It counts
changed stands and species and checks that collision dimensions follow
the selected species using distinct test cylinders. It does not measure
the accuracy of a particular tree's authored collision shape. An unchanged
recipe should report zero changes. Omit the control for shader timing.

## Diagnosing a missing tree

In the editor, open **World Channels** on the active scene. Expand
**Source → Canopy candidate** and press **At cursor** to inspect the last
map or viewport contact. The standalone App has the same panel under
terrain settings and can start at the camera. Enter world XZ and press
**Inspect** to query a particular cell. Use West, East, North or South
to inspect a neighbor, including across a generation tile boundary.

The panel reconstructs one generation tile only when requested. A changed
brush revision clears the previous result. The sample is the jittered
site in the containing cell, which can differ from the nearest trunk.
Compare the density threshold with the random draw before investigating
rendering. An accepted candidate shows the species asset, scale, tint and
packed stand tickets. Acceptance does not guarantee visibility or residency.
**Copy JSON** captures the decision. For automation, see the
[canopy queries](editor_tcp.md#inspect-a-canopy-cell).

To investigate the source data, add both options to the usual
`tools/forest_descent.py` build command.

```text
--woodland-trace-dir ../trace-20-19 --woodland-trace-tile 20 19
```

Choose a new directory outside the output tree and source indices from
0 to 39. In this example X spans 0 to 1000 m and Z spans −1000 to 0 m.
Compare the grayscale PNGs in manifest order. The first includes altitude
and route thinning. Disabled passes have no image. The final population
snapshot reads the persisted mask and can include rock clearance alongside
other population changes. Deltas count source texels, not accepted trees.
