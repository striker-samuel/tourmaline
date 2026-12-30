# World probe baking

Lighting districts can cross a scene page boundary. An island with a single
resident geometry page can still have hundreds of separately addressed
DDGI pages and a spatially queried reflection field.

See the [compact terrain storage design](ddgi_terrain_storage.md) for the island budget and the proposed division between terrain lighting and interior pages.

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
from the table below. Registration uses floor division even west or south
of the origin.
The renderer rejects more than 512 unique pages per bake. Keep jobs local
to the camera and small enough for available memory. Each ten-key page
uses 6.08 MiB before packaging. The planner groups sites into 256 m
districts, with up to 16 sites per job by default.

## Continuous terrain coverage

Use `coverage` for diffuse lighting across a landmass. The planner needs
NumPy and Pillow. It scans every height texel in the footprint of each
cell, including the bilinear filter support on either side of tile seams.
It excludes regions wholly below sea level. The vertical envelope runs
from the higher of sea level and the lowest sample, less `--margin`
(default 24 m), to the highest sample plus `--canopy` (default 64 m).
An envelope includes space for structures, but it does not inspect their
meshes. Check basements, towers and bridges separately.

| Level | Probe spacing | Cell side | Typical use |
| --- | ---: | ---: | --- |
| 0 | 2 m | 14 m | Rooms and doors |
| 1 | 4 m | 28 m | Streets and courtyards |
| 2 | 16 m | 112 m | Approaches and hillsides |
| 3 | 192 m | 1344 m | Distant terrain |

```powershell
python tools/world_probe_plan.py coverage $terrain --sea-level 29
python tools/world_probe_plan.py coverage $terrain --sea-level 29 --level 3 --out island
python tools/world_probe_plan.py coverage $terrain --sea-level 29 --level 2 --bounds -3680 9700 -3100 10280 --out approach
```

Leave off `--out` for a count and byte estimate. The level 3 field has a
464-page limit so its resident directional copy fits a single 64 MiB pool.
The planner checks this budget before writing or baking a plan and again
when combining plans. `--batch` sets the number of
pages per bake job (default 384, maximum 512). Coverage jobs have no
cubemap sites. A separate `plan` job can supply authored pins and local
detail. Keep each signed XYZ and level combination unique across jobs.

## Weather on shared faces

A bake samples the weather channel at the 8 × 8 world lattice columns
of each page. All heights in a column use the same local ground climate.
This keeps a shared probe independent of the page and the baking camera.
Sky intensity interpolates with daylight. The local storm response tints
and attenuates the sun. The DDGI fingerprint includes the storm and
daylight sky multipliers from those columns. Recook previous bakes on
worlds with weather. The runtime reads the same probe records as before.

## Fixed lamps

Enable **DDGI bounce** in the light Inspector on stationary spot and point
lights that should illuminate nearby surfaces indirectly. New lights default
to off. The scene stores the choice on the light, for example

```text
setLightAttr -ref 0 -at ddgiBounce -type "bool" -v on;
```

The live trace and the offline bake sample the fixed colour, intensity,
range and cone at each diffuse hit. They trace a shadow segment to the lamp
against the ray scene. Cookies and animated light functions affect direct
lighting only. The separate static flag controls whether a light is omitted
from forward shading. Leave it off for a lamp that also needs direct light.

The renderer filters lamps against the reach of the active probe grids.
Up to 64 qualifying lamps participate per flight. Additional lamps are
skipped in scene order with a warning. A fixed lamp contributes at every
solar key. Rebake the pages after moving a lamp or changing its settings.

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

To preview a fixed weather state, pass `--weather clear`, `--weather storm` or
`--weather heavyStorm` when creating a `plan` or `coverage` directory. Omit
it to use authored weather at each location. The saved plan controls both
DDGI and the cube sweep. The baker ignores the shell's weather override.
Use separate plan and output directories for each profile. The collector
rejects mixed profiles and changes to a baked district's weather setting.

Keep each profile's pages and filtered reflections together in a separate
package. Launch it with the matching `TOURMALINE_WEATHER` setting. The
runtime checks probe climate in the DDGI fingerprint. A storm override can
invalidate all the pages of a daylight bake even when the mesh is unchanged.
Check the validated page count and far field in the log after loading.

Use `--job=-16_27_0` to select an individual job by ID. Completed jobs
can stay in the same survey while new ones run. Existing output logs and
face paths prevent accidental overwrites. Jobs use the same ten sun keys
for both lighting systems. The DDGI run uses 3840 × 2160 at 0.75 scale.
For a long offline bake, `--compact-preview` reduces the DDGI host window
to 640 × 360 while retaining the probe dimensions, ray count and sun keys.
Use the normal size for performance comparisons. The separate cubemap sweep renders 512 × 512 linear HDR faces and resolves
to 128 × 128 before filtering. Allow 240 MiB of raw faces per site.

Rebake pages produced before DDGI transport v5. The reader rejects earlier
transport fingerprints. Probe tracing still reaches the configured distance
for lighting. The blend pass bounds each visibility sample to 2.2 probe
spacings before accumulating distance and squared distance. This covers
a cell diagonal plus relocation while limiting the contribution of open
sky rays in directions that also see a nearby wall. The narrower angular
filter applies only to visibility. Live sampling moves up to 8% of fine
spacing toward the eye, capped at 12 cm, so an inside corner on a grid
plane can retain room-side probes. The baked field stays world anchored.

At openings, a directional bin can mix short hits on the wall with
long rays through the opening. The mean distance can then exceed the
distance to a receiver behind the jamb. Surface shading limits the
weight of such probes using the relative spread of the measured depths.
The cap applies to full baked pages before normalizing the tap weights.
It leaves the inner half of the mean distance unchanged. Live probe
histories change as the grid scrolls, and the six-lobe far field combines
much broader directions. Both retain their original visibility test.
This receiver filter requires no additional page data.

Run `python tools/world_probe_plan.py audit survey --also survey2` before
collection to check shared DDGI probes across districts from the same
bake. This optional NumPy check reads the ten irradiance grids and the
shared visibility grid. Use `--job <id>` to check a finished district
while others bake. Invalid samples, changing probe validity or movement
over 0.1 mm between sun keys fail the audit. Exit 2 means that shared faces
at the same spacing differ. The JSON report includes example page pairs.
Compare their weather, geometry and lighting inputs before rebaking.
Review empty pages against terrain heights. A fully buried page can be
empty by design. Valid counts include shared probes once per page.

Use `collect survey joined --also survey2` for disjoint districts from
the same world. Collection checks expected page names, layout, solar
headers, lengths, duplicate positions and the face data before publishing
the output. Use a fresh output path. A DDGI-only collection produces
`ddgimanifest` and the page files. For collections with reflection sites,
copy `joined/capture.radiance` to the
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

**Fine DDGI only** is the default runtime policy. Hybrid GI blends the
camera's live fine grid into level-zero baked pages (2 m spacing). With
no valid fine page, the configured ambient fallback applies. A coarse-only
district therefore has no baked contribution in this mode. This setting
does not resample pages or change the bake plan.

Clear **Fine DDGI only** in the GI controls or set
`TOURMALINE_DDGI_FINE_ONLY=0` to restore the previous multi-level policy.
The far field loads on first request and can stay allocated while disabled
so pending frames can finish safely.

Set `TOURMALINE_AMBIENT=ddgibaked` to isolate the bake. A world with more
than 32 pages automatically requests pages within 128 m. Set
`TOURMALINE_DDGI_STREAM_RADIUS` to a positive radius up to 2048 m to force
that path for smaller tests or change the search distance. Small sets
otherwise use full residency. The streamed table selects at most 32 nearby
pages, transfers one immutable page per frame within the shared 8 MiB
scene upload allowance and waits for readers before reusing a slot.
Previously uploaded pages can remain cached outside the active table.
With coarse pages enabled, the window reserves up to ten entries for
horizon pages, prioritizing the
nearest broad page at startup. The remaining entries follow the closest
local cells. Full pages win in order of increasing spacing, with manifest
order breaking ties at a shared face.

Pak projects the coarsest level onto six directional lobes for each probe
and sun key. The compact `.ddgifar` record also stores relocation and
directional visibility moments. The renderer accepts only records matching
validated source pages and, with coarse pages enabled, uses this field when the full window
misses. Missing or invalid data can still leave holes. An indexed page
count measures which inputs loaded, while the cascade view shows which
probes contributed at the visible surfaces.
Enable `TOURMALINE_HITCH_LOG` with a positive millisecond threshold for
`DdgiStream` events. Use the cascade view to check actual coverage.

The GPU window bounds VRAM. The host still reads the scene package and
validates lighting inputs at startup, and Cook reads the combined radiance
file. Budget host memory and disk accordingly. A streamed table is for
playback. Rebuild changed districts offline and repack the result.
