# Interactive DDGI page baking

## Runtime

Automatic GI adds one camera-following DDGI grid to scenes with an enabled
SH9 field. The default 16 × 8 × 16 grid has 1.5 m spacing. Its contribution
fades out by about 10 m horizontally or 4 m vertically. Opaque and masked
default-lit meshes use live irradiance where valid, then matching baked
pages for missing samples. Beyond the grid they keep their existing
lightmaps, volume lighting, SH9 or sky. Scenes without SH9 keep their
previous lighting selection.

| `TOURMALINE_DDGI` | Behavior |
| --- | --- |
| Unset | Automatic GI uses the near grid in SH9 scenes. |
| `0` | Disable the automatic DDGI layer for a comparison. |
| `1` | Select full DDGI with fine and coarse cascades and baked pages at distance. |
| `baked` | Skip DDGI tracing and sample matching pages. Automatic GI in SH9 scenes keeps the near fade. |

Tracing and baking require hardware ray queries and a ready TLAS.
A device without ray queries can sample matching baked pages and keeps
the underlying ambient wherever no page applies. The baked-only pin
does not disable ray queries for unrelated passes.

The strength slider blends the existing diffuse ambient with the combined
page and live field. Zero preserves the original ambient on both device
paths. Raw irradiance and cascade debug views show coverage independently
of strength, including on devices that can only sample published pages.

## Editor and scheduling

- Use the GI panel to register the scene bounds, select the iteration budget
  and enable baking. The renderer processes one full iteration each frame.
  One working volume stays on the same page until convergence. Its grid
  has 8 × 8 × 8 probes at 2 m spacing, with 64 rays per probe per iteration.
- `EditorApp::InvalidateBakeForEdit` approximates transform edits with a
  buffered world-space sphere. The renderer expands the region for probe
  reach. Other edits and unknown bounds invalidate the queue. Exact old
  and new bounds for long moves remain open.
- After the last iteration, `DownloadDataFromBuffers` blocks until the copy
  completes. An intervening edit discards that result. Recording, download
  or allocation failures leave work pending. Progress counts published
  pages, independent of optional disk output.
- Loaded and registered pages share a limit of 512 unique keys. A warning
  reports partial coverage. Pool growth appends buffer pairs, keeping
  earlier addresses valid. Both slots of a page descriptor point to its
  published data, separate from the working volume.

## Persistence and compatibility

`WriteBakedPage` injects the page and manifest into the world. Setting
`SetBakeOutputDir` or `TOURMALINE_DDGI_BAKE` also requests disk output
as `<x>_<y>_<z>.ddgipage` and `ddgimanifest`. The loader reads
`gi/<scene>.ddgimanifest` and its listed paths from world bake payloads.
To package a fixed-light bake, run the GPU baker on the original cooked
pak. Use a fresh directory, a fixed clock and enough frames to converge
all pages. For a 16-page Sponza scene at 16 iterations, 600 frames suffice.
The readback blocks during baking. Measure frame time in a separate run.

```powershell
$env:TOURMALINE_TIME_OF_DAY = "10"
$env:TOURMALINE_DDGI = "1"
$env:TOURMALINE_DDGI_BAKE = "bake-10"
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
.\Benchmark.exe --pak original/Reflections.pak --disable_control --bench 600 --lean
Remove-Item Env:TOURMALINE_DDGI_BAKE
.\Pak.exe content --tour Reflections.tour --out-pak staged/Reflections.pak --ddgi-pages bake-10 --verify on
$env:TOURMALINE_DDGI = "baked"
.\Benchmark.exe --pak staged/Reflections.pak --disable_control --bench 600 --lean
```

Run these commands from the build directory with the original content
and tour paths adjusted as needed. Leave `TOURMALINE_DAY_SECONDS` unset.
Keep the same pak stem because the host uses it as the scene ID.
`--ddgi-pages` accepts the GPU baker's flat manifest and embeds only the
listed files. Assembly checks page names, header and payload sizes,
grid layout and consistent lighting. The runtime compares the fingerprints
with the loaded world. Verify the loaded page count in the `[DDGI]` log.
`TOURMALINE_DEBUGVIEW=ddgi_cascades` shows live fine coverage in green,
coarse in blue and baked coverage in orange. Magenta means no DDGI
contribution. The lit view still uses the underlying ambient there.

A page set represents one sun position. Loading skips fixed pages during
clock playback and rejects a different sun. A clock change after loading
also gates sampling. During playback the live field tracks the sun, and
a view without live tracing uses its normal ambient including solar SH9.
Rebake older pages to include the clock and stable material texture IDs.

The 120-byte page header uses its former reserved word for the transport
configuration fingerprint. **Rebake pages with missing fingerprints.**
The loader checks the grid, nearby mesh and material data, environment,
static lights, ray settings and algorithm revision. Iteration count is a
quality setting. Worlds that discard CPU mesh uploads contribute mesh
identity, bounds and counts instead of full vertex and index bytes.
Changing geometry while preserving that metadata can escape detection.
Texture references use asset URIs and include source bytes when retained.
If the runtime has discarded those bytes, changing pixels at the same URI
requires an explicit rebake.

## Open work

- Neighboring pages trace shared border probes independently. Check seams
  and cross-page feedback before relying on continuity.
- Measure frame time during readback, convergence, page lookup cost and
  GPU memory use. See [validation](ddgi_correctness_validation.md).

The adapter remains a foundation, not a complete editor service or a new cooked
asset format. The current DDGI transport uses compact material approximations.
Do not claim CPU bake parity or a performance improvement without measurements.
