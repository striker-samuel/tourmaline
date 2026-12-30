# World probe baking

Lighting districts can cross a scene page boundary. An island with a single
resident geometry page can still have hundreds of separately addressed
DDGI pages and a spatially queried reflection field.

## Survey

Run the cost estimate first. The default 2048 m spacing is a **sparse
survey**. It samples widely separated locations and leaves large gaps in
diffuse coverage. Use smaller spacing and bounds around playable areas.
The grid stays anchored to the source terrain when the bounds change.
Heights use the same bilinear sampling across RG16 tile edges as the terrain.
The planner skips automatic sites at or below sea level.

```powershell
python tools/world_probe_plan.py plan $terrain --sea-level 29
python tools/world_probe_plan.py plan $terrain --sea-level 29 --spacing 28 --bounds -4020 6990 -3970 7030 --pins pins.json --out survey
```

The optional pins file includes the world transforms of authored cubemap
nodes. For example, the following node and survey row describe the same
site. Keep the node in the final world definition. Supplying the JSON alone
only schedules the capture.

```text
createCubemap -p 0 -name "MeadowLanding" -t -3992 236.7 7008 -v 22;
```

```json
[{"position":[-3992,236.7,7008],"radius":22}]
```

Each site requests a 14 m and a 28 m DDGI cell containing the capture
position. Inspect the signed page keys for cliffs, bridges and interiors.
A cell contains 8 × 8 × 8 probes at 2 or 4 m spacing. To add vertical
layers or contiguous corridors, extend the job's `pages` array in
`districts.json` and its matching `pages.txt` before baking. Each line in
the text file is `x y z cascade` with integer grid coordinates and cascade
0 or 1. Registration uses floor division even west or south of the origin.
The renderer rejects more than 512 unique pages per bake. Keep jobs local
to the camera and small enough for available memory. Each ten-key page
uses 6.08 MiB before packaging. The planner groups sites into 256 m
districts, with up to 16 sites per job by default.

## Bake, collect and package

Use a static input package with the same world stem, geometry, material,
terrain, weather, light and ray-hull settings as the intended output.
The baker records the full world through Benchmark, including terrain and
GPU placement. The DDGI rays can only hit geometry present in the ray
scene and the supported heightfield path. Keep the shared pipeline cache
enabled. Make a fresh output directory for a new bake.

```powershell
python tools/world_probe_plan.py bake survey --exe $benchmark --pak $inputPak
python tools/world_probe_plan.py collect survey joined
```

Use `--job=-16_27_0` to select an individual job by ID. Completed jobs
can stay in the same survey while new ones run. Existing output logs and
face paths prevent accidental overwrites. Jobs use the same ten sun keys
for both lighting systems. The DDGI run uses 3840 × 2160 at 0.75 scale.
The separate cubemap sweep renders 512 × 512 linear HDR faces and resolves
to 128 × 128 before filtering. Allow 240 MiB of raw faces per site.

Use `collect survey joined --also survey2` for disjoint districts from
the same world. Collection checks expected page names, layout, solar
headers, lengths, duplicate positions and the face data before publishing
the output. Use a fresh output path. Copy `joined/capture.radiance` to the
registered capture source plus the suffix `.radiance`, e.g.
`content/gi/cubemaps/<guid>.cubemanifest.radiance` for a `giAsset` of kind
`captures`. Supply these options to the normal project cook and package steps.

```text
Cook ... --cubemap on --cubemap-size 128 --cubemap-solar on --cubemap-streamed on
Pak ... --ddgi-pages joined --verify on
```

With streamed captures enabled, authored cubemap nodes and explicit extra
positions stay pinned. Each must match one rendered position within 1 cm.
A missing or ambiguous match fails the cook. Pinned rows consume the shared
64-slot capacity and stay resident even outside their influence radius.
The other rows follow spatial demand. Without the switch all rendered rows
are pinned.

## Playback

Set `TOURMALINE_AMBIENT=ddgibaked` to isolate the bake. A world with more
than 32 pages automatically requests pages within 128 m. Set
`TOURMALINE_DDGI_STREAM_RADIUS` to a positive radius up to 2048 m to force
that path for smaller tests or change the search distance. Small sets
otherwise use full residency. The streamed table selects at most 32 nearby
pages, transfers one immutable page per frame within the shared 8 MiB
scene upload allowance and waits for readers before reusing a slot.
Previously uploaded pages can remain cached outside the active table.
Enable `TOURMALINE_HITCH_LOG` with a positive millisecond threshold for
`DdgiStream` events. Use the cascade view to check actual coverage.

The GPU window bounds VRAM. The host still reads the scene package and
validates lighting inputs at startup, and Cook reads the combined radiance
file. Budget host memory and disk accordingly. A streamed table is for
playback. Rebuild changed districts offline and repack the result.
