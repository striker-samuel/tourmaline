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

## Follow-up for placement and streaming

Ecotope placement rules should generate **asset collections per world
tile**. Each collection should identify the contributing palette rows and
placement rules and list stable project registry IDs for the meshes,
materials, textures, impostors and procedural assets they require.
Derive this from the indexed paint before reducing it to surface weights.
Include both sides of a painted blend and the dependencies of each LOD.

Use those collections for streaming prefetch and release. Deduplicate
shared IDs across active tiles and retain an asset while any active
collection needs it. Invalidate affected collections when paint, a rule,
a row or its registry dependencies change. Collection generation and
streaming are future work.
