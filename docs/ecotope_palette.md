# Indexed ecotope painting

Open the terrain in **World Channels** or **World Map**. Expand **Ecotope
table** to add and name a row. Its numeric index stays stable when the name
or surface mix changes. Choose one row or enable **Blend rows**, select a
second and set the proportion of the second row. The brush weight and flow
control how much of that mixture the stroke applies. A preset can store the
two indices and blend. Indices belong to the current terrain, so choose
another row if a preset refers to a missing entry.

## What the table controls

Up to 32 rows resolve into the existing meadow, heath and wetland surface
responses. Heath and wetland are bytes with a combined maximum of 255.
Meadow takes the remainder. The ground, grass, simulation, water and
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

`ecotopes.bin` contains the ECO1 table and painted tiles in row-major
order. Its little-endian header holds the four magic bytes, tile count per
axis and tile side as uint32, then the row count as a byte. A row is a
byte-length UTF-8 name (1 to 63 bytes) followed by heath and wetland.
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
