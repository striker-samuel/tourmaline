# Painting world channels

Open **World Map** with **C** in the editor and select **Ecotopes**. With an
attached terrain, the editor loads its source in the background. You can
also browse to the directory containing `terrain.meta`, height and mask PNGs.
For 3D painting select **Brush > World channels**. Both views work on the
same document when bound to the same source. The current
editor can open up to 8 × 8 height tiles and 48 × 48 mask tiles.

## Brushes

Choose a saved brush or edit **World channel weights and targets**. Each
weight controls how strongly a dab affects that channel. Zero locks it,
including during smoothing and restoration. The default assets for Meadow,
Heath, Wetland and Wet meadow use the same tool. Each is a text file in
`editor/brush_presets`. Change the name and use **Save preset** to make a copy.

| Channel | Target | What consumes it |
| --- | --- | --- |
| `surface.ecotope` | Palette rows, sampled mix or foundation weights | Ground and grass colors on ecotope terrain, wetland placement rejection |
| `placement.density` | Probability from 0 to 1 | Procedural placement where the graph reads the green mask |
| `terrain.coverage` | Solid fraction from 0 to 1 | Terrain holes and navigation support. Below 0.5 is a hole |

Use **Row operation** to blend palette rows, remove just the chosen rows,
or fill unpainted weight. The picker preserves up to four painted rows and
the weight left for the local source. Selecting a new row returns to manual
blending. Density and coverage support Set, Add, Subtract, Multiply, Minimum
and Maximum. The [interaction guide](editor_brush_interactions.md) explains
how to register new operations.

A stroke multiplies the channel weight by brush flow, radial falloff and
optional pen pressure. Radius and elevation limits are in metres. Spacing
is a fraction of radius. The slope limit is in degrees. Paint with the
left button. Alt samples targets and keeps the locks. Shift smooths across
tile boundaries. Ctrl restores from the source as opened. Esc cancels the
current stroke. Pan with the middle or right button.

Select a channel overlay to inspect the result. Undo and redo operate on
whole strokes. Resolution changes have a separate reset button. **Save
source** writes changed PNGs and any changed resolution properties. The
editor checks for external edits before saving and verifies each staged file
before replacing it. The save is atomic per file. Rebuild the pak with
`Pak --terrain` and reload the scene to see the result in play. The separate
atmosphere zone definitions are unaffected by paint.

## World resolution

Use **World channel resolution** to set a world default and independent
overrides. For example, the following properties in `terrain.meta` reduce
the two smooth ecotope weights to half resolution and density to quarter
resolution. Height, coverage and navigation stay full resolution.

```ini
resolution.world=full
resolution.surface.ecotope=half
resolution.placement.density=quarter
```

All properties are optional. The world defaults to full. A missing channel
override or `inherit` follows the world. The other keys are
`resolution.terrain.height`, `resolution.terrain.coverage` and
`resolution.navigation.walkable`. A brush never changes these properties.
Half and quarter refer to each axis and preserve the original extent.
The source stays at 1024² height samples and 256² mask pixels per tile.

| Per tile or patch | Full | Half | Quarter |
| --- | ---: | ---: | ---: |
| Height, R16 UNORM | 1024² | 512² | 256² |
| Each mask | 256² | 128² | 64² |
| Navigation cells over 64 m | 64² | 32² | 16² |

Keep full height around small building pads. Coarser navigation can miss
narrow obstacles. Height filtering averages decoded 16-bit values. The mask
filter averages ecotope weights together, keeps holes through minimum
coverage and retains zero-density exclusions. Navigation spacing changes
independently of the 2 m by 1 m agent and its 0.3 m ground probe.

## Texture layout and use

Cooks with [world palettes](world_palette.md) use TRM4 metadata for the
64-byte table. Other new terrain cooks use TRM3 metadata. Both layouts
use little-endian R16 UNORM ground and shadow heights. The reader also
accepts TRM2 paks. Masks use linear
UNORM. Matching resolutions share one RGBA8 texture in heath, density,
wetland, coverage order. Mixed layouts keep heath and wetland together
in RG8. Density and coverage use another RG8 if their resolutions match,
or individual R8 textures if they differ. This avoids unused components
in a three-channel group. Meadow is derived from the two stored weights.

The example above needs 100 KiB per mask tile before compression, down
from 256 KiB. For game code, `ResolutionProfile::Textures()` gives dimensions,
formats and byte offsets. `tour::worldchannels::ChannelTextures::UploadMasks`
takes one cooked mask page. `Get(Lane)` returns a shared texture handle and
component. Keep its owner alive until all consuming GPU work completes.
The terrain renderer already reads one packed RGBA8 word per patch sample.
It does not allocate another texture copy per tile. The fixed patch cache
and the 4096-wide height atlas cap still apply. File size savings do not
directly predict GPU memory or frame time.

For a new CPU surface, call `WorldChannels::SurfaceDescriptor` before
allocating its tiles. The descriptor uses the registry's world profile or
the supplied per-channel override and preserves the shared edge vertex.
Registered channels keep their allocation for their lifetime.
