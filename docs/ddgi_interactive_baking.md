# Interactive DDGI page baking

## Runtime

In DDGI mode the two scrolling cascades blend into published world-space
pages at the outer grid faces. Devices without ray queries can read pages
and fall back to sky IBL when none are loaded. Tracing and baking require
a ready TLAS and hardware ray queries.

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
Staging these files in a cooked pak remains open.

The 120-byte page header uses its former reserved word for the transport
configuration fingerprint. **Rebake pages with missing fingerprints.**
The loader checks the grid, nearby mesh and material data, environment,
static lights, ray settings and algorithm revision. Iteration count is a
quality setting. Worlds that discard CPU mesh uploads contribute mesh
identity, bounds and counts instead of full vertex and index bytes.
Changing geometry while preserving that metadata can escape detection.

## Open work

- Neighboring pages trace shared border probes independently. Check seams
  and cross-page feedback before relying on continuity.
- Measure frame time during readback, convergence, page lookup cost and
  GPU memory use. See [validation](ddgi_correctness_validation.md).

The adapter remains a foundation, not a complete editor service or a new cooked
asset format. The current DDGI transport uses compact material approximations.
Do not claim CPU bake parity or a performance improvement without measurements.
