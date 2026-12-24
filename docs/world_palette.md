# World palettes

Open **World → World palette** in the viewer. Enable a group such as
**Soil** to list the world's biomes in paint order. Each swatch shows the
blended result at full coverage. Expand a biome to edit the inputs that
contribute to its blend and see which other biomes share each input.
For example, editing Snow's blue input also changes Frost pine on the
island. Expand a simulation row to see its four blended values.

An input unused by any biome remains available under **Source mask only**
for terrain with unpainted areas. Worlds without `terrain/ecotopes` show
only the source inputs. Hover the World Map with Ecotopes enabled to see
the nearest painted IDs, names and coverage separately from mask weights.

Use `base`, `red` and `blue` in `terrain.meta`. Older files can still use
`meadow`, `heath` and `wetland` respectively. Base is the remainder. Each table row
stores its own UTF-8 name of up to 255 bytes, excluding the terminator.

In the editor open **C → Ecotopes**, load a terrain source folder and
expand **World palette**. Enable the groups you want, expand a biome to
edit its inputs and choose an overlay channel to see where their values blend.
**Apply to all biomes** copies the selected input across the entire group,
including all four fields for simulation.
Clearing a group restores its built-in values. For an overhead preview,
enable **Water preview** and set the sea level. The preview mixes bed and
deep colors at the local depth. Turn off water preview to inspect the
individual mask or palette overlays beneath the surface.

**Save source** writes the editor settings to `terrain.meta`. Recook
the terrain pak to update the game. The viewer changes the live world
only. **Copy palette rows** copies all enabled groups, so replace existing
`palette.` lines when pasting. A palette-only edit leaves the mask PNGs
untouched.

## Values

Each group uses the Base, Red and Blue weights from
`surface.ecotope`. Painting changes those weights for all groups together.
A uniform group ignores this spatial variation. The underlying terrain
mask determines whether an entire body of water has one color. Paint its
seabed if you want a gradient between inlets and the open sea.

| Group | Color | Fourth component |
| --- | --- | --- |
| `water` | Deep water scattering | Absorption multiplier, 0 to 4 |
| `shallows` | Bed color | Ripple strength, 0 to 2 |
| `ground` | Soil albedo before rock and shoreline effects | Dry roughness, 0 to 1 |
| `grass` | Blade tint before per-blade variation | Base height in metres, 0 to 2 |
| `simulation` | Moisture, fertility and traction | Warmth, all four in 0 to 1 |

Colors are six hexadecimal sRGB digits. The shader and CPU decode them
before blending in linear space. Scalars use 8-bit linear quantization.
The simulation values are game inputs. The engine does not prescribe
movement, weather or plant growth rules. The runtime map shows these
values on hover with the ecotope overlay enabled.

A partial group uses default entries for omitted keys. The following
example changes deep water, blue-input shallows and simulation data.

```ini
palette.water.base=102B5D,0.65
palette.water.red=0C6574,1.3
palette.water.blue=364E31,2.4
palette.shallows.blue=958547,0.28
palette.simulation.blue=1,0.7,0.38,0.6
```

## Procedural habitats

In a version 2 effects map, habitat names are authored keys. Bind each to
`base`, `red`, `blue` or the height overlay `altitude` with `altitudeLine`.
The legacy `snow` and `snowLine` spellings remain readable. Multiple names
can share one mask. A shared asset palette loads once per mask. Use the
same settings for shared material banks, effect palettes and weather
profiles, or the loader will report a conflict.

## Access from game code and shaders

```cpp
using namespace tour::worldchannels;
auto& terrain = context.world()->terrainSource;
auto& palette = terrain.hfield.meta.palette;
palette.Set(PaletteBank::Water, PaletteKey::Blue, {.21f, .31f, .19f, 2.4f});
if (auto fields = terrain.SamplePalette(PaletteBank::Simulation, x, z)) {
    const float traction = fields->z;
    // Feed the local traction into the game's movement model.
}
```

Edit the table on the world update thread before rendering. A lookup
returns an empty optional outside the terrain or for an inactive group.
CPU queries use the cooked mask resolution and may page in a tile.
For many samples with known weights use `WorldPalette::Blend` directly.

```hlsl
#include "world_palette.hlsli"
float3 weights = PaletteWeights(paint.rb);
float4 fields = WorldPaletteSample(pcT.frameUniforms, PALETTE_SIM, weights, float4(0,0,1,0));
```

## Layout and cost

TRM4 extends the TRM3 metadata by 64 bytes when any group is enabled.
The first three 16-byte rows hold one RGBA8 word per visual group.
The final row holds three simulation words and a group mask. The same
words occupy reserved space at byte 1792 of the frame uniforms. TRM2 and
TRM3 retain the original shading defaults. No palette index texture or
extra mask channel is allocated.

Uniform water uses two triangles per block. Spatial water shares the
resident terrain root grid and interpolates decoded attributes across
its triangles. This adds vertices while keeping the draw count fixed.
The coarse grid avoids color changes during terrain LOD swaps. Fine
paint features smaller than the root spacing can be missed on water.
Grass and soil follow their terrain LOD. CPU queries retain the finer
cooked values.
