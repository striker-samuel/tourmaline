# World effects

A terrain world can own procedural assets, water, weather, the daylight clock
and material palettes. The renderer activates them when it loads the world.
Gameplay can supply moving bodies for interactive wind and powder. A free
camera still gets the ambient effects when there are no bodies.

## Authoring

Put a version 2 JSON definition in `terrain/world.effects`. Give each graph
a stable 32-character lowercase hexadecimal GUID in its `.procedural.meta`
file. Stage graph and metadata pairs under `terrain/effects/`. The terrain
cooker resolves GUIDs recursively. Renaming a graph with its metadata leaves
its bindings intact.

This example uses three assets from [the sample library](../tools/procedurals).
The wave and surface graphs run globally. Only the snow ecotope activates
the powder graph.

```json
{
  "version": 2,
  "waterLevel": 29,
  "startHour": 5.95,
  "daySeconds": 312,
  "procedurals": [
    "b285fa9d6c824e619f782ebd8659293d",
    "1c3907fed613479394ec4bb679e070f8"
  ],
  "ecotopes": {
    "summit": { "mask": "snow", "assets": "powder" }
  },
  "assetPalettes": {
    "powder": {
      "snowLine": 1650,
      "procedurals": ["2f97f795ad0444cfaed093c4f3c38f89"]
    }
  }
}
```

[Forest descent](../tools/forest_descent.py) stages six examples. Project
assets with matching GUIDs take precedence over the examples during staging.

| Asset | Effect |
| --- | --- |
| [alpine](../tools/procedurals/alpine.procedural) | Wind-driven flakes around the camera and local powder from motion |
| [cliff_streamers](../tools/procedurals/cliff_streamers.procedural) | Wind streaks on the mountain |
| [rolling_wake](../tools/procedurals/rolling_wake.procedural) | Swept wind volumes affecting grass and particles |
| [island_surface](../tools/procedurals/island_surface.procedural) | Grass placement and varying foam ribbons |
| [beach_stones](../tools/procedurals/beach_stones.procedural) | Instanced shoreline detail meshes |
| [breakers](../tools/procedurals/breakers.procedural) | Ocean wave settings and pulsed GPU spray |

## Execution

The terrain cook validates the graphs and writes the definition and a
GUID-keyed table of referenced graphs into the SMPA entry
`terrain/world.effects` (CBOR envelope version 1, 4 MiB limit). Duplicate
asset identities, missing references, invalid connections and route budget
overflows fail the cook. The loader validates and compiles the embedded
graphs once. A cooked launch needs no loose graph files or demo settings.

Graph evaluation on the CPU produces emitter, wind and surface parameters.
The GPU computes the waterline from terrain triangles, writes shoreline
segments, and uses the same segments for indirect foam drawing and particle
emission. A `WaveSpray` producer connected to `GpuSprites` works independently
of a `FoamRibbon` renderer. The producer's `waveSpeed`, `swell`, `chop` and
`whitecaps` parameters tune the ocean shader in the range 0 to 4, with 1
as the default. Water stays a continuous shaded surface. The GPU simulates
and draws the droplets, snow and gust sprites. No coastline scan or particle
readback runs on the CPU.

The world budget is eight sprite routes, four wind layers, four mesh layers
and four foam layers. Motion can supply up to 32 bodies. With no motion,
motion-dependent emitters keep their slots and emit nothing. Surface
placement samples the palette at each candidate. Camera and motion effects
use weights at their respective anchors.

For a standalone check, open the cooked package with `Benchmark --pak
<path> --no-vfs --bench 120` and a camera over the coast. Check the
`[WorldEffects]` route counts in the log. The six sample graphs produce
four sprite routes, one wind layer, two mesh layers and one foam layer.
The terrain and particle tests cover package round-tripping, invalid assets,
the shore emitter and the CPU/GPU parameter layout.

## Forest descent verification

The rolling demo and the standalone camera use the same packaged assets.
The demo supplies the bodies and the camera choreography. A 312-second day
starts at 05:57 to keep the shore in low sunlight. The optional reflection
bake renders 23 positions with 10 solar keys each. It captures the terrain,
vegetation, sky and water, excludes the moving actors and transient sprites,
and stores 128-pixel cubemap faces. Clouds retain their captured phase in
reflections even as the live sky animates.

On the RTX 5070 Ti, the first descent created the shoreline compute pipeline
on frame 5186, taking the frame to 411.49 ms. Worlds with water and either
foam or spray now populate the render graph's compute pipeline cache during
load. No warm-up dispatch, command buffer bind or extra submit is needed.

The repeat used 9,000 frames, immediate presentation, the disk pipeline
cache, fixed benchmark exposure, SMAA T2x and bilinear scaling from
2880 by 1620 to 3840 by 2160. The shoreline kernel was created before
the first simulation tick. The repeat also benefited from a warm driver
cache. It does not measure a cold launch.

| Metric | Restored world with pipeline compiled at load |
| --- | ---: |
| Mean CPU work | 1.87 ms |
| Mean GPU time | 8.90 ms |
| Mean frame time | 11.48 ms |
| Frame p95 / p99 | 13.95 / 17.37 ms |
| Maximum | 25.34 ms |
| Restart including 56 tiles | 17.19 ms |
| Frames above 16.67 ms | 97 of 9,000 |

Both runs reached the sea with 31 bodies and 453 trunk contacts.
[The earlier TLAS comparison](forest_queue_profile.md) used the original
forest lighting and placement. Its numbers isolate a different change.
